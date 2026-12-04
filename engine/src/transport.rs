use super::*;
use std::{
    io::{Read, Write},
    sync::{Arc, mpsc},
    thread,
};

const FRAME_LIMIT: usize = 128 * 1024;
const PROTOCOL_VERSION: u32 = 1;

#[cfg(windows)]
mod windows_clipboard;
#[cfg(windows)]
mod windows_folder;

#[derive(Deserialize)]
#[serde(rename_all = "snake_case")]
enum ModelsAction {
    Apply,
    Default,
    Rescan,
}

#[derive(Deserialize)]
pub struct Request {
    pub(super) text: String,
    #[serde(default)]
    pub(super) options: Options,
}

#[derive(Deserialize)]
#[serde(tag = "type", rename_all = "snake_case")]
enum Command {
    #[cfg(windows)]
    Clipboard {
        protocol: u32,
        text: Option<String>,
    },

    PickFolder {
        protocol: u32,
        #[serde(default)]
        ui_strings: HashMap<String, String>,
    },
    Init {
        root: PathBuf,
        protocol: u32,
        active_root: Option<PathBuf>,
        threads: Option<usize>,
        cache_mib: Option<usize>,
        #[serde(default)]
        ui_strings: HashMap<String, String>,
    },
    Speak {
        id: u64,
        #[serde(default)]
        include_prepared_text: bool,
        #[serde(flatten)]
        request: Request,
    },
    Preview {
        id: u64,
        #[serde(flatten)]
        request: Request,
    },
    Cancel {
        id: u64,
    },
    Preload {
        options: Options,
    },
    Locale {
        ui_strings: HashMap<String, String>,
    },
    Models {
        action: ModelsAction,
        root: Option<PathBuf>,
    },
    FinishModels {
        activate: bool,
    },
    Shutdown,
}

fn receive(input: &mut impl Read) -> Result<Command> {
    let mut size = [0_u8; 4];
    input.read_exact(&mut size)?;
    let size = u32::from_le_bytes(size) as usize;
    ensure!((2..=FRAME_LIMIT).contains(&size), "Invalid frame size");
    let mut frame = vec![0; size];
    input.read_exact(&mut frame)?;
    ensure!(frame[0] == b'J', "Invalid command frame");
    Ok(serde_json::from_slice(&frame[1..])?)
}

fn write_frame(out: &mut impl Write, kind: u8, bytes: &[u8]) -> Result<()> {
    ensure!(bytes.len() < FRAME_LIMIT, "Oversized response");
    out.write_all(&(bytes.len() as u32 + 1).to_le_bytes())?;
    out.write_all(&[kind])?;
    out.write_all(bytes)?;
    out.flush()?;
    Ok(())
}

fn message(out: &mut impl Write, json: Value) -> Result<()> {
    write_frame(out, b'J', &serde_json::to_vec(&json)?)
}

fn ready_reply(engine: &Engine, threads: usize, folder_error: &str) -> Value {
    json!({"type":"ready","protocol":PROTOCOL_VERSION,"catalog":engine.capabilities(),
        "engine_version":env!("CARGO_PKG_VERSION"),"phonon_version":env!("XSPEAK_PHONON_VERSION"),"threads":threads,
        "cache_mib":xn_gemm::packed_cache::budget_bytes() / (1024 * 1024),
        "model_root":engine.root,"model_root_error":folder_error})
}

fn models_reply(engine: &Engine) -> Value {
    json!({"type":"models","catalog":engine.capabilities(),
        "model_root":engine.root,"model_root_error":""})
}

fn check_catalog_frame(reply: &Value) -> Result<()> {
    ensure!(
        serde_json::to_vec(reply)?.len() < FRAME_LIMIT,
        locale::message("error.catalog_large")
    );
    Ok(())
}

pub fn serve() -> Result<()> {
    let first = receive(&mut std::io::stdin().lock())?;
    let mut output = std::io::stdout().lock();
    if let Command::PickFolder {
        protocol: PROTOCOL_VERSION,
        ui_strings,
    } = first
    {
        locale::set_catalog(ui_strings);
        #[cfg(windows)]
        let result = windows_folder::browse();
        #[cfg(not(windows))]
        let result: Result<Option<PathBuf>> = Err(locale::message("error.picker").into());
        let reply = match result {
            Ok(path) => json!({"type":"folder_pick","path":path}),
            Err(error) => json!({"type":"folder_pick","detail":locale::detail(&error)}),
        };
        return message(&mut output, reply);
    }
    #[cfg(windows)]
    if let Command::Clipboard {
        protocol: PROTOCOL_VERSION,
        text,
    } = first
    {
        let ok = if let Some(text) = text {
            windows_clipboard::copy(&text)
        } else if let Some(text) = windows_clipboard::paste() {
            let mut rest = text.as_str();
            while !rest.is_empty() {
                let split = rest.floor_char_boundary(8192);
                message(
                    &mut output,
                    json!({"type":"clipboard","text":&rest[..split]}),
                )?;
                rest = &rest[split..];
            }
            true
        } else {
            false
        };
        return message(&mut output, json!({"type":"clipboard","ok":ok}));
    }
    let Command::Init {
        root,
        protocol: PROTOCOL_VERSION,
        active_root,
        threads,
        cache_mib,
        ui_strings,
    } = first
    else {
        bail!("Expected protocol {PROTOCOL_VERSION} initialization");
    };
    locale::set_catalog(ui_strings);
    let threads = crate::configure_engine(threads, cache_mib)?;
    let (send, commands) = mpsc::sync_channel(16);
    let cancelled = Arc::new(AtomicU64::new(0));
    let control = Arc::clone(&cancelled);
    thread::spawn(move || {
        let mut input = std::io::stdin().lock();
        while let Ok(command) = receive(&mut input) {
            match command {
                Command::Cancel { id } => control.store(id, Ordering::Release),
                Command::Shutdown => break,
                _ => {
                    if send.try_send(command).is_err() {
                        break;
                    }
                }
            }
        }
        control.store(u64::MAX, Ordering::Release);
    });
    let mut errors = Vec::new();
    let custom = active_root.and_then(|path| {
        open_custom_root(path)
            .and_then(|candidate| {
                check_catalog_frame(&ready_reply(&candidate, threads, ""))?;
                Ok(candidate)
            })
            .map_err(|e| errors.push(locale::detail(&e)))
            .ok()
    });
    let mut engine = custom.unwrap_or_else(|| {
        Engine::open(root.clone()).unwrap_or_else(|error| {
            errors.push(
                locale::format_message(
                    "error.folder_read",
                    &[
                        ("path", &root.display().to_string()),
                        ("detail", &locale::detail(&error)),
                    ],
                )
                .to_string(),
            );
            Engine {
                root: root.clone(),
                models: Vec::new(),
                voices: Vec::new(),
                loaded: None,
            }
        })
    });
    let folder_error = errors.join(". ");
    let mut reply = ready_reply(&engine, threads, &folder_error);
    if check_catalog_frame(&reply).is_err() {
        engine.models.clear();
        engine.voices.clear();
        reply = ready_reply(
            &engine,
            threads,
            &locale::message("error.catalog_large").to_string(),
        );
    }
    message(&mut output, reply)?;
    let mut candidate = None;
    while let Ok(command) = commands.recv() {
        match command {
            Command::Preload { options } => {
                let detail = engine
                    .preload(&options)
                    .err()
                    .map(|error| locale::detail(&error));
                message(
                    &mut output,
                    json!({
                        "type":"preloaded", "loaded_model":engine.loaded_model(), "detail":detail,
                        "loaded_weight_format":engine.loaded_weight_format(),
                        "cache_bytes":xn_gemm::packed_cache::stats().0
                    }),
                )?;
            }
            Command::Locale { ui_strings } => locale::set_catalog(ui_strings),
            Command::Speak {
                id,
                include_prepared_text,
                request,
            } => {
                use std::cell::RefCell;
                let out = RefCell::new(&mut output);
                let stopped = || matches!(cancelled.load(Ordering::Acquire), value if value == id || value == u64::MAX);
                let result = engine.render(
                    &request.text,
                    &request.options,
                    stopped,
                    |offset, samples| {
                        for (index, block) in samples.chunks(1920).enumerate() {
                            let mut pcm = Vec::with_capacity(16 + block.len() * 4);
                            pcm.extend_from_slice(&id.to_le_bytes());
                            pcm.extend_from_slice(&((offset + index * 1920) as u64).to_le_bytes());
                            for sample in block {
                                pcm.extend_from_slice(&sample.to_le_bytes());
                            }
                            write_frame(*out.borrow_mut(), b'P', &pcm)?;
                        }
                        Ok(())
                    },
                    |text| {
                        if include_prepared_text {
                            message(
                                *out.borrow_mut(),
                                json!({"type":"prepared","id":id,"text":text}),
                            )?;
                        }
                        Ok(())
                    },
                );
                let mut terminal = match result {
                    Ok(stats) => json!({"type":"done","id":id,"status":"ok","stats":stats}),
                    Err(_) if stopped() => json!({"type":"done","id":id,"status":"cancelled"}),
                    Err(error) if error.is::<AudioLimit>() => {
                        json!({"type":"done","id":id,"status":"output_limit","detail":error.to_string()})
                    }
                    Err(error) => {
                        json!({"type":"done","id":id,"status":"engine_error","detail":locale::detail(&error)})
                    }
                };
                terminal["loaded_model"] = json!(engine.loaded_model());
                terminal["loaded_weight_format"] = json!(engine.loaded_weight_format());
                terminal["cache_bytes"] = json!(xn_gemm::packed_cache::stats().0);
                message(&mut output, terminal)?;
            }
            Command::Preview { id, request } => {
                let result = engine
                    .resolve(&request.options)
                    .and_then(|(_, lang, _, _)| {
                        prepare(
                            &request.text,
                            lang,
                            request.options.radio_profile,
                            &request.options.lexicon,
                            &request.options.annotations,
                        )
                    });
                let reply = match result {
                    Ok(text) => json!({"type":"preview","id":id,"text":text}),
                    Err(error) => json!({"type":"preview","id":id,"detail":locale::detail(&error)}),
                };
                message(&mut output, reply)?;
            }
            Command::Models {
                action,
                root: requested,
            } => {
                ensure!(candidate.is_none(), "A folder change is already pending");
                let result = (|| -> Result<(Engine, Value)> {
                    let next = match action {
                        ModelsAction::Default => Engine::open(root.clone())?,
                        ModelsAction::Rescan if engine.root != root => {
                            open_custom_root(engine.root.clone())?
                        }
                        ModelsAction::Rescan => Engine::open(engine.root.clone())?,
                        ModelsAction::Apply => open_custom_root(
                            requested.with_context(|| locale::message("error.folder_enter"))?,
                        )?,
                    };
                    check_catalog_frame(&ready_reply(&next, threads, ""))?;
                    let reply = models_reply(&next);
                    check_catalog_frame(&reply)?;
                    Ok((next, reply))
                })();
                match result {
                    Ok((next, reply)) => {
                        candidate = Some(next);
                        message(&mut output, reply)?;
                    }
                    Err(error) => message(
                        &mut output,
                        json!({"type":"models","detail":locale::detail(&error)}),
                    )?,
                }
            }
            Command::FinishModels { activate } => {
                let next = candidate.take().context("No validated folder to finish")?;
                if activate {
                    engine = next;
                }
                message(&mut output, json!({"type":"models_finished"}))?;
            }
            _ => bail!("Unexpected command"),
        }
    }
    Ok(())
}

fn open_custom_root(path: PathBuf) -> Result<Engine> {
    ensure!(
        path.is_absolute(),
        crate::locale::message("error.folder_absolute")
    );
    ensure!(
        path.is_dir(),
        locale::format_message(
            "error.folder_missing",
            &[("path", &path.display().to_string())]
        )
    );
    let engine = Engine::open(path)?;
    ensure!(
        engine.models.iter().any(|model| model.available),
        locale::format_message(
            "error.folder_empty",
            &[("path", &engine.root.display().to_string())]
        )
    );
    Ok(engine)
}
