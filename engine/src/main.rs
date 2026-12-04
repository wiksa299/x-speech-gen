mod locale;
mod model_files;
mod prepare;
mod transport;

use anyhow::{Context, Result, bail, ensure};
use prepare::{Annotation, RadioProfile, Rule, prepare};
use ptts::{
    checkpoint::{Checkpoint, ResolveOptions},
    preprocess::{Lang, Normalize},
    synth::{DeviceKind, Quant, SpeechOptions, Synth},
};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    collections::{HashMap, HashSet},
    fs,
    io::{BufRead, BufReader},
    ops::RangeInclusive,
    path::{Path, PathBuf},
    sync::atomic::{AtomicU64, Ordering},
    time::Instant,
};

const RATE: u32 = 24_000;
const MAX_SAMPLES: usize = RATE as usize * 60;
const TEMPERATURE: RangeInclusive<f32> = 0.0..=2.0;
const GUIDANCE: RangeInclusive<f32> = 1.0..=5.0;
const DURATION_DELTA: RangeInclusive<f32> = -0.5..=0.5;
const MAX_TOKENS_PER_CHUNK: RangeInclusive<usize> = 1..=200;
const GAIN_DB: RangeInclusive<f32> = -24.0..=12.0;

fn range_bounds<T: Copy>(range: RangeInclusive<T>) -> [T; 2] {
    [*range.start(), *range.end()]
}

#[derive(Debug)]
struct AudioLimit;

impl std::fmt::Display for AudioLimit {
    fn fmt(&self, out: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(out, "{}", locale::message("error.audio_limit"))
    }
}

impl std::error::Error for AudioLimit {}

const MODELS: [(&str, &[&str]); 3] = [
    ("phonon-31m-en", &["en"]),
    ("phonon-40m-en", &["en"]),
    ("phonon-40m-multilingual", &["en", "fr", "es", "de", "pt"]),
];
const DEFAULT_MODEL: &str = "phonon-40m-en";

#[derive(Deserialize, Serialize)]
struct Voice {
    voice_id: String,
    name: String,
    language: String,
    locale: String,
    #[serde(skip_serializing)]
    filename: String,
}

#[derive(Deserialize, Default)]
#[serde(deny_unknown_fields)]
struct Options {
    model: Option<String>,
    language: Option<String>,
    voice: Option<String>,
    #[serde(default)]
    radio_profile: RadioProfile,
    temperature: Option<f32>,
    seed: Option<u64>,
    guidance: Option<f32>,
    duration_delta: Option<f32>,
    max_tokens_per_chunk: Option<usize>,
    gain_db: Option<f32>,
    weight_format: Option<WeightFormat>,
    #[serde(default)]
    lexicon: Vec<Rule>,
    #[serde(default)]
    annotations: Vec<Annotation>,
}

struct Settings {
    temperature: f32,
    seed: u64,
    guidance: f32,
    duration_delta: f32,
    max_tokens: usize,
    gain: f32,
}

impl Options {
    fn settings(&self) -> Result<Settings> {
        let temperature = self.temperature.unwrap_or(0.3);
        let guidance = self.guidance.unwrap_or(1.0);
        let duration_delta = self.duration_delta.unwrap_or(0.0);
        let max_tokens = self.max_tokens_per_chunk.unwrap_or(50);
        let gain_db = self.gain_db.unwrap_or(0.0);
        ensure!(
            TEMPERATURE.contains(&temperature),
            crate::locale::message("error.temperature")
        );
        ensure!(
            GUIDANCE.contains(&guidance),
            crate::locale::message("error.guidance")
        );
        ensure!(
            DURATION_DELTA.contains(&duration_delta),
            crate::locale::message("error.duration")
        );
        ensure!(
            MAX_TOKENS_PER_CHUNK.contains(&max_tokens),
            crate::locale::message("error.tokens")
        );
        ensure!(
            GAIN_DB.contains(&gain_db),
            crate::locale::message("error.gain")
        );
        Ok(Settings {
            temperature,
            seed: self.seed.unwrap_or(42),
            guidance,
            duration_delta,
            max_tokens,
            gain: 10.0_f32.powf(gain_db / 20.0),
        })
    }
}

#[derive(Serialize)]
struct Model {
    id: &'static str,
    languages: &'static [&'static str],
    available: bool,
    format: &'static str,
    formats: Vec<WeightFormat>,
    guidance: bool,
}

#[derive(Clone, Copy, PartialEq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
enum WeightFormat {
    Q8,
    Safetensors,
}

impl WeightFormat {
    fn filename(self) -> &'static str {
        match self {
            Self::Q8 => "model.q8.gguf",
            Self::Safetensors => "model.safetensors",
        }
    }
}

fn validate_model_file<T>(path: &Path, validate: impl FnOnce(&Path) -> Result<T>) -> Result<T> {
    (|| {
        ensure!(path.is_file(), "Expected a regular file");
        validate(path)
    })()
    .with_context(|| {
        locale::format_message("error.model_file", &[("path", &path.display().to_string())])
    })
}

fn inspect_model(path: &Path, errors: &mut Vec<anyhow::Error>) -> (Vec<WeightFormat>, bool) {
    let mut formats = Vec::new();
    for format in [WeightFormat::Q8, WeightFormat::Safetensors] {
        let file = path.join(format.filename());
        if !file.is_file() {
            continue;
        }
        let validate = match format {
            WeightFormat::Q8 => model_files::gguf,
            WeightFormat::Safetensors => model_files::safetensors,
        };
        match validate_model_file(&file, validate) {
            Ok(()) => formats.push(format),
            Err(error) => errors.push(error),
        }
    }
    if formats.is_empty() {
        return (formats, false);
    }
    let supporting_files = (|| -> Result<bool> {
        let config = validate_model_file(&path.join("config.json"), |file| {
            Ok(ptts::checkpoint::read_config(file)?)
        })?;
        validate_model_file(&path.join("tokenizer.json"), |file| {
            ensure!(
                file.metadata()?.len() <= 8 * 1024 * 1024,
                "Tokenizer exceeds the size limit"
            );
            ptts::tok::Tok::open(file)?;
            Ok(())
        })?;
        validate_model_file(
            &path.join("default-voice.safetensors"),
            model_files::safetensors,
        )?;
        Ok(config.cfg_null_audio_empty)
    })();
    match supporting_files {
        Ok(guidance) => (formats, guidance),
        Err(error) => {
            errors.push(error);
            (Vec::new(), false)
        }
    }
}

impl Model {
    fn weight_format(&self, requested: Option<WeightFormat>) -> Result<WeightFormat> {
        requested
            .or_else(|| self.formats.first().copied())
            .filter(|format| self.formats.contains(format))
            .with_context(|| crate::locale::message("error.model"))
    }
}

struct Loaded {
    model: String,
    format: WeightFormat,
    voices: [Option<String>; 2],
    next_voice: usize,
    duration_delta: f32,
    synth: Synth,
}

struct Engine {
    root: PathBuf,
    voices: Vec<Voice>,
    models: Vec<Model>,
    loaded: Option<Loaded>,
}

const VOICE_SLOTS: [&str; 2] = ["selected", "alternate"];

impl Engine {
    fn open(root: PathBuf) -> Result<Self> {
        let mut voices = Vec::new();
        let mut ids = HashSet::new();
        let catalog = root.join("voices.jsonl");
        if catalog.is_file() {
            ensure!(
                catalog.metadata()?.len() <= 256 * 1024,
                crate::locale::message("error.catalog_large")
            );
            for (index, line) in BufReader::new(fs::File::open(&catalog)?)
                .lines()
                .enumerate()
            {
                let line = line?;
                if line.trim().is_empty() {
                    continue;
                }
                let voice: Voice = serde_json::from_str(&line).with_context(|| {
                    crate::locale::format_message(
                        "error.catalog_line",
                        &[
                            ("path", &catalog.display().to_string()),
                            ("line", &(index + 1).to_string()),
                        ],
                    )
                })?;
                ensure!(
                    !voice.voice_id.is_empty()
                        && voice.voice_id.len() <= 48
                        && voice
                            .voice_id
                            .bytes()
                            .all(|byte| byte.is_ascii_alphanumeric() || b"-_".contains(&byte))
                        && voice.filename == format!("voices/{}.safetensors", voice.voice_id)
                        && voice.name.len() <= 120
                        && voice.locale.len() <= 24
                        && ["en", "fr", "es", "de", "pt"].contains(&voice.language.as_str()),
                    crate::locale::message("error.catalog_voice")
                );
                ensure!(
                    ids.insert(voice.voice_id.clone()) && ids.len() <= 256,
                    crate::locale::message("error.catalog_ids")
                );
                let path = root.join(&voice.filename);
                if path.is_file() && model_files::safetensors(&path).is_ok() {
                    voices.push(voice);
                }
            }
            voices.sort_by(|a, b| {
                (&a.language, &a.name, &a.voice_id).cmp(&(&b.language, &b.name, &b.voice_id))
            });
        }
        let mut errors = Vec::new();
        let models: Vec<_> = MODELS
            .iter()
            .map(|&(id, languages)| {
                let (formats, guidance) = inspect_model(&root.join("models").join(id), &mut errors);
                let format = match formats.first() {
                    Some(WeightFormat::Q8) => "q8",
                    Some(WeightFormat::Safetensors) => "safetensors",
                    None => "",
                };
                Model {
                    id,
                    languages,
                    format,
                    available: !formats.is_empty(),
                    formats,
                    guidance,
                }
            })
            .collect();
        if !models.iter().any(|model| model.available)
            && let Some(error) = errors.into_iter().next()
        {
            return Err(error);
        }
        Ok(Self {
            root,
            models,
            voices,
            loaded: None,
        })
    }

    fn capabilities(&self) -> Value {
        json!({"models":self.models,"voices":self.voices,
            "radio_profiles":["sera","faa"],
            "aviation_tags":2,
            "limits":{"temperature":range_bounds(TEMPERATURE),"guidance":range_bounds(GUIDANCE),
                      "duration_delta":range_bounds(DURATION_DELTA),"gain_db":range_bounds(GAIN_DB),
                      "max_tokens_per_chunk":range_bounds(MAX_TOKENS_PER_CHUNK)}})
    }

    fn resolve<'a>(&'a self, options: &'a Options) -> Result<(&'a Model, Lang, &'a str, PathBuf)> {
        let id = options.model.as_deref().unwrap_or(DEFAULT_MODEL);
        let model = self
            .models
            .iter()
            .find(|model| model.id == id && model.available)
            .with_context(|| crate::locale::message("error.model"))?;
        let voice_id = options.voice.as_deref().unwrap_or("default");
        let selected = if voice_id == "default" {
            None
        } else {
            Some(
                self.voices
                    .iter()
                    .find(|voice| voice.voice_id == voice_id)
                    .with_context(|| crate::locale::message("error.voice_id"))?,
            )
        };
        let language = options
            .language
            .as_deref()
            .or(selected.map(|voice| voice.language.as_str()))
            .unwrap_or("en");
        ensure!(
            model.languages.contains(&language),
            crate::locale::message("error.language_model")
        );
        let lang = language
            .parse::<Lang>()
            .map_err(|_| anyhow::anyhow!(crate::locale::message("error.language")))?;
        if let Some(voice) = selected {
            ensure!(
                voice.language == language,
                crate::locale::message("error.language_voice")
            );
            return Ok((
                model,
                lang,
                &voice.voice_id,
                self.root.join(&voice.filename),
            ));
        }
        if language != "en" {
            let preferred = match language {
                "fr" => "Hélène",
                "es" => "Celia",
                "de" => "Mika",
                _ => "Marcelo",
            };
            let voice = self
                .voices
                .iter()
                .find(|v| v.language == language && v.name == preferred)
                .or_else(|| self.voices.iter().find(|v| v.language == language))
                .with_context(|| crate::locale::message("error.no_voice"))?;
            return Ok((
                model,
                lang,
                &voice.voice_id,
                self.root.join(&voice.filename),
            ));
        }
        Ok((
            model,
            lang,
            "default",
            self.root
                .join("models")
                .join(id)
                .join("default-voice.safetensors"),
        ))
    }

    fn loaded_model(&self) -> Option<&str> {
        self.loaded.as_ref().map(|loaded| loaded.model.as_str())
    }

    fn loaded_weight_format(&self) -> Option<WeightFormat> {
        self.loaded.as_ref().map(|loaded| loaded.format)
    }

    fn preload(&mut self, options: &Options) -> Result<()> {
        let (model, _, voice, path) = self.resolve(options)?;
        let (id, format, voice) = (
            model.id,
            model.weight_format(options.weight_format)?,
            voice.to_owned(),
        );
        self.load_voice(id, format, &voice, &path)?;
        Ok(())
    }

    fn load_voice(
        &mut self,
        id: &str,
        format: WeightFormat,
        voice: &str,
        voice_path: &Path,
    ) -> Result<(bool, usize)> {
        let cold = self
            .loaded
            .as_ref()
            .is_none_or(|loaded| loaded.model != id || loaded.format != format);
        if cold {
            self.loaded = None;
            let quant = match format {
                WeightFormat::Q8 => Quant::Q80,
                WeightFormat::Safetensors => Quant::F32,
            };
            let checkpoint = Checkpoint::resolve(
                self.root.join("models").join(id),
                ResolveOptions {
                    quant,
                    weights: Some(format.filename()),
                },
            )?;
            let synth = checkpoint
                .builder(Normalize::OFF)
                .device(DeviceKind::Cpu)
                .build()?;
            ensure!(
                synth.sample_rate() == RATE,
                crate::locale::message("error.rate")
            );
            self.loaded = Some(Loaded {
                model: id.to_owned(),
                format,
                voices: [None, None],
                next_voice: 0,
                duration_delta: 0.0,
                synth,
            });
        }
        let loaded = self.loaded.as_mut().unwrap();
        let slot = match loaded
            .voices
            .iter()
            .position(|cached| cached.as_deref() == Some(voice))
        {
            Some(slot) => slot,
            None => {
                let slot = loaded.next_voice;
                loaded.synth.add_voice_file(VOICE_SLOTS[slot], voice_path)?;
                loaded.voices[slot] = Some(voice.to_owned());
                slot
            }
        };
        loaded.next_voice = 1 - slot;
        Ok((cold, slot))
    }

    fn render(
        &mut self,
        text: &str,
        options: &Options,
        mut stopped: impl FnMut() -> bool,
        mut samples: impl FnMut(usize, &[f32]) -> Result<()>,
        mut prepared_text: impl FnMut(&str) -> Result<()>,
    ) -> Result<Value> {
        let began = Instant::now();
        let settings = options.settings()?;
        let (model, lang, voice, voice_path) = self.resolve(options)?;
        ensure!(
            settings.guidance == 1.0 || model.guidance,
            crate::locale::message("error.no_guidance")
        );
        let (id, format, voice) = (
            model.id,
            model.weight_format(options.weight_format)?,
            voice.to_owned(),
        );
        let prepared = prepare(
            text,
            lang,
            options.radio_profile,
            &options.lexicon,
            &options.annotations,
        )?;
        prepared_text(&prepared)?;
        if stopped() {
            bail!(crate::locale::message("status.cancelled"));
        }
        let (cold, slot) = self.load_voice(id, format, &voice, &voice_path)?;
        let loaded = self.loaded.as_mut().unwrap();
        if loaded.duration_delta != settings.duration_delta {
            loaded.synth.set_conditions(HashMap::from([(
                "duration_delta".to_owned(),
                settings.duration_delta.to_string(),
            )]))?;
            loaded.duration_delta = settings.duration_delta;
        }
        let setup_ms = began.elapsed().as_secs_f64() * 1000.0;
        let overrides = SpeechOptions::default()
            .voice(VOICE_SLOTS[slot])
            .temperature(settings.temperature)
            .seed(settings.seed)
            .cfg_coef(settings.guidance)
            .max_tokens_per_chunk(settings.max_tokens);
        let mut offset = 0;
        let mut first_ms = None;
        {
            if stopped() {
                bail!(crate::locale::message("status.cancelled"));
            }
            let stream = loaded.synth.stream_with(&prepared, &overrides)?;
            for chunk in stream {
                if stopped() {
                    bail!(crate::locale::message("status.cancelled"));
                }
                let mut chunk = chunk?;
                if chunk.is_empty() {
                    continue;
                }
                if offset + chunk.len() > MAX_SAMPLES {
                    return Err(AudioLimit.into());
                }
                ensure!(
                    chunk.iter().all(|sample| sample.is_finite()),
                    crate::locale::message("error.nonfinite")
                );
                if first_ms.is_none() {
                    first_ms = Some(began.elapsed().as_secs_f64() * 1000.0);
                }
                for sample in &mut chunk {
                    *sample = (*sample * settings.gain).clamp(-1.0, 1.0);
                }
                samples(offset, &chunk)?;
                offset += chunk.len();
            }
        }
        if stopped() {
            bail!(crate::locale::message("status.cancelled"));
        }
        ensure!(offset > 0, crate::locale::message("error.empty_audio"));
        Ok(
            json!({"model":id,"voice":voice,"language":lang.as_str(),"weight_format":format,"samples":offset,
            "cold":cold,"setup_ms":setup_ms,"first_ms":first_ms,"total_ms":began.elapsed().as_secs_f64()*1000.0}),
        )
    }
}

fn configure_engine(requested: Option<usize>, cache_mib: Option<usize>) -> Result<usize> {
    let available = std::thread::available_parallelism().map_or(1, usize::from);
    let threads = requested.unwrap_or(2).clamp(1, available);
    // xn sets RAYON_NUM_THREADS as well. Call it before any helper threads exist.
    xn::set_num_threads(threads);
    xn_gemm::packed_cache::set_budget_mb(cache_mib.unwrap_or(16).min(256));
    rayon::ThreadPoolBuilder::new()
        .num_threads(threads)
        .build_global()?;
    Ok(threads)
}

fn main() -> Result<()> {
    let args: Vec<_> = std::env::args_os().skip(1).collect();
    if args.len() == 1 && args[0] == "--version" {
        println!("{} {}", env!("CARGO_BIN_NAME"), env!("CARGO_PKG_VERSION"));
        return Ok(());
    }

    if args.len() == 1 && args[0] == "--build-id" {
        println!(concat!("XSPEAK_BUILD_ID:", env!("XSPEAK_BUILD_ID"), ":end"));
        return Ok(());
    }

    if args.is_empty() {
        transport::serve()
    } else if args.len() == 3 && args[0] == "prepare" {
        let lang = args[1]
            .to_str()
            .context("Expected language")?
            .parse::<Lang>()
            .map_err(anyhow::Error::msg)?;
        println!(
            "{}",
            prepare(
                args[2].to_str().context("Expected UTF-8")?,
                lang,
                RadioProfile::default(),
                &[],
                &[]
            )?
        );
        Ok(())
    } else if args.len() == 4 && args[0] == "check" {
        configure_engine(None, None)?;
        let mut engine = Engine::open(PathBuf::from(&args[1]))?;
        let request: transport::Request = serde_json::from_reader(fs::File::open(&args[2])?)?;
        let mut wav = hound::WavWriter::create(
            Path::new(&args[3]),
            hound::WavSpec {
                channels: 1,
                sample_rate: RATE,
                bits_per_sample: 32,
                sample_format: hound::SampleFormat::Float,
            },
        )?;
        let stats = engine.render(
            &request.text,
            &request.options,
            || false,
            |_, chunk| {
                for &sample in chunk {
                    wav.write_sample(sample)?;
                }
                Ok(())
            },
            |text| {
                eprintln!("{text}");
                Ok(())
            },
        )?;
        wav.finalize()?;
        println!("{stats}");
        Ok(())
    } else {
        bail!(
            "Usage: {} [prepare LANGUAGE TEXT | check ROOT REQUEST.json OUTPUT.wav]",
            env!("CARGO_BIN_NAME")
        )
    }
}
