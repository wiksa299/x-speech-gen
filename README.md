# X-Speech Speak

X-Speech Speak is a local text-to-speech provider for X-Plane 12.4.4 and later. Other plugins can use it for announcements, copilot replies, and spoken checklists. Gradium Phonon runs on the CPU. Complete packages include the models and voices for offline use.

Version **0.1.0-beta.12** targets testing in X-Plane on Windows x64 (x86-64-v3). It aligns the secondary-model settings and Activity header with the interface guide and adds an inset beside the vertical scrollbar in every tab. The ABI is v1. The complete beta package includes all three Q8 Phonon models and their voice catalog. In-simulator validation is pending. The planned platforms for the stable release are Windows and Linux with an x86-64-v3 CPU, and macOS 15 or later on Apple Silicon and Intel.

GitHub Actions produces build artifacts for the plugins and helper. Use the [packaging steps](#package-a-build) to assemble a complete offline ZIP with the models and voices.

## Install and test

1. With X-Plane closed, extract the package and place the `X-Speech-Speak` and `X-Speech-Speak-Diagnostic` folders in `Resources/plugins`.
2. If the models come in a separate archive, copy `models/`, `voices/`, and `voices.jsonl` from that archive into `Resources/plugins/X-Speech-Speak`.
3. Start X-Plane, open **Plugins → X-Speech Speak → Settings**, and select a model, speech language, and default voice. In the **Default Voice** card, select **Listen to voice** to play a short phrase using that voice. Select **Stop** to end playback. Client plugins can request a different voice. Set the default radio profile to **SERA (Europe)** or **FAA (United States)**. X-Plane's preferences folder stores the settings. The initial model is Phonon 40M English with SERA.
4. Open **Test**, select a radio profile for the test or use the saved default, and edit the sample. Select **Preview pronunciation** to inspect the prepared text or **Listen** to hear the result with the default model, language, and voice.
5. In **X-Speech Speak Diagnostic**, toggle **Streaming** to switch between a stream and a complete buffer. Open **Activity** in the provider to inspect recent client requests. Each entry shows queue time, the delay to the first audio callback and the total time from acceptance, the audio delivered, and any error.

| Gradium model | Languages | Catalog voices | License |
| --- | --- | ---: | --- |
| [Phonon 31M English](https://huggingface.co/gradium/phonon-31m-en) | English | 37 | Apache 2.0 |
| [Phonon 40M English](https://huggingface.co/gradium/phonon-40m-en) | English | 37 | CC BY-NC 4.0 |
| [Phonon 40M Multilingual](https://huggingface.co/gradium/phonon-40m-multilingual) | English, French, Spanish, German, and Brazilian Portuguese | 102, including 15 French and 25 Spanish voices | CC BY-NC 4.0 |

Complete packages include the shared [Phonon Voices](https://huggingface.co/gradium/phonon-voices) catalog and the three Q8 models. Find voices by language, accent, or ID.

### Interface Language

In the **Interface Language** card at the bottom of **Settings**, select **Follow X-Plane** (the default), **English**, **Français**, or **Español**. This updates both plugins and saves the choice in `X-Speech-Speak-ui.json` in X-Plane’s preferences folder. With **Follow X-Plane** selected, the plugins use the simulator language when enabled.

The voice preview uses the selected **speech** language. Select the multilingual model and a Spanish voice to hear the Spanish sample while using the French interface. Client requests keep their own speech language and radio profile.

Both plugins read UTF-8 JSON files from `Resources/plugins/X-Speech-Speak/locales/`. To edit a translation, change the values in `fr.json`, `es.json`, or `en.json`. To add another language for **Follow X-Plane**, copy `en.json` to its language code, for example `it.json`. Keep the keys and named placeholders such as `{count}` and `{seconds}`. You can reorder placeholders in the sentence. Disable and re-enable both plugins, or restart X-Plane, to load your changes.

A missing entry uses the English text. If a file is missing or invalid, the plugin records the issue in X-Plane’s `Log.txt` and uses the English fallback. An embedded English catalog is available even when the external English file is missing.

Japanese (`ja.json`), simplified Chinese (`zh.json`), and Korean (`ko.json`) catalogs use compatible system fonts. On Windows, install the matching language fonts if needed. On Linux, the plugin detects Noto Sans CJK in the system font directories or Droid Sans Fallback. If no detected font covers the catalog, the plugin logs the issue and uses English.

### Pronunciation preview and text fields

In **Test**, **Preview pronunciation** prepares the text with the selected radio profile without generating audio. Hover over **Sample text** for the preview hint. If other requests are running, the preview displays its queue status. Use **Cancel** to discard a waiting or in-progress preview.

Speak’s audio previews start with 240 ms buffered or as soon as a shorter preview is complete. After an underrun they wait for the buffer to refill, then resume from the next sample.

The text fields accept copy and paste from the system clipboard. Clipboard operations run in the background and pending operations are cancelled when Speak closes. On Windows, the bundled helper handles the system clipboard in a separate process. A paste is discarded if you leave the target field while the clipboard is being read. Clipboard failures are shown in the window. On Linux, clipboard support uses `wl-copy` and `wl-paste` on Wayland or `xclip` on X11. Japanese, Chinese, and Korean text in the sample and model path can use compatible system fonts, regardless of the interface language.

### Engine controls

The main window opens at 720 × 610 and can be resized down to 480 units wide. Buttons wrap when room runs out, and model loading settings stack in narrower windows.

The **Engine** card shows whether the helper is starting, ready, on standby, suspended, disabled, or unavailable. If a launch fails or the helper disconnects or times out, the card displays the reason while the provider retries automatically. The engine is enabled by default. **Disable engine** stops both helpers, releases their models, and prevents startup on subsequent simulator launches. Select **Enable engine** to make it available again. **Suspend engine** stops the helpers for the current plugin session. Select **Resume** to start again. These controls and **Restart engine** are available once work in progress has finished. A suspended or disabled provider returns `XSPEAK_UNAVAILABLE` for synthesis and still offers Activity and Diagnostics.

**Threads per helper** defaults to two. The setting controls both xn and Rayon within each helper. **Parallel helpers** defaults to one, so requests for either model share a single queue and only one runs at a time. Select two to allow a second helper to generate audio while the primary helper is busy. The displayed total is the per-helper count multiplied by the number of helpers allowed to run in parallel. Speak caps this total at the host's logical CPU count.

**xn cache per helper** sets the memory limit for packed model weights retained by each helper. It defaults to **16 MiB** and offers **0, 16, 32, 64, and 256 MiB**. A value of **0** disables this cache. Diagnostics shows the usage and combined budget of the running helpers, updated after model preparation and synthesis.

The thread, helper and cache settings take effect on engine startup. Use **Restart engine** to apply them while the engine is idle. X-Plane's preferences folder stores these engine settings in `X-Speech-Speak-engine.json`.

**First audio block timeout** defaults to **6 seconds** from the time a request leaves the queue. It covers text preparation and any model or voice loading. **Timeout between audio blocks** defaults to **3 seconds**. It restarts after each block received from Phonon and also covers the wait for the final reply. Both settings apply to streaming and complete delivery. An edit takes effect at the start of the next synthesis without an engine restart.

**Engine RAM (models included)** shows the combined resident memory of the running helpers in MiB. Resident memory can include shared pages in each process. Speak samples it every two seconds while the settings window is open. The Engine card and Diagnostics share the same reading. A dash appears when the helpers are stopped or the reading is unavailable.

### Model loading and unloading

Select a model in the **Models** card, then click **Set as primary model** to save it as the default. Until you confirm, local previews and client requests that inherit the default use the previous selection. Compatible speech language and voice settings carry over.
If the saved model or voice is temporarily unavailable, Speak uses compatible defaults when the active folder contains a model in the selected weight format. Settings and `GET_CAPABILITIES` show the effective selection. When a reload finds the original model and voice again, Speak restores them. Explicitly choosing a model, language, or voice during fallback saves the displayed combination as your new preference. Editing unrelated settings preserves your original selection.
The provider owns `X-Speech-Speak.json` and writes it in the background. It journals synthesis edits in `X-Speech-Speak.json.pending` before committing them and removes the journal after saving the matching revision. Speak finishes pending local writes on shutdown and replays a remaining journal at startup, including when the engine is disabled. An invalid value in the saved settings falls back to its default. Other settings are still restored.

The card shows one line per loaded model in its upper-right corner and identifies the secondary model when present. **Quantization (all models)** defaults to **Q8**, which is included with the three models in complete packages. Select **F32** when the requested model has Safetensors weights. The selected format applies to both helpers. A request for a model without that format receives `XSPEAK_MODEL_UNAVAILABLE`.

**Load primary model** defaults to **On first use**. **On engine start** prepares the default model and voice in the background at startup and after you confirm a model or quantization change, or change the default voice. Preloading produces no audio.

**Unload primary model** offers three policies.

| Policy | When the helper releases the model |
| --- | --- |
| **After each use** | When the synthesis queue becomes empty. A model preloaded at startup stays ready for the first synthesis. |
| **On engine stop** | When you disable, suspend, or restart the engine, disable the provider, or exit X-Plane. |
| **After inactivity** | Once the queue is idle for the selected **1–60 minutes**. The default is **5 minutes**. |

The provider keeps the model catalog available after unloading. On standby, the next synthesis wakes the helper and loads the requested model. Re-enabling, resuming, or restarting the engine applies the configured load policy.

**Allow clients to load another model** defaults to **Disallowed**. When enabled, the secondary helper loads the client’s requested model on first use. It can retain one model at a time. Requests for a different model wait for the secondary helper to finish, then replace its model. The primary helper continues using the saved default. The secondary helper can also serve the default model when two syntheses are enabled and the primary helper is busy.

**Unload secondary model** controls how long the secondary helper keeps its last model loaded. **After each use** is the default and releases it when it has no more work. **After inactivity** keeps it for **1–60 minutes**. **On engine stop** retains it while the engine stays active or until it needs to load a different model. When model overrides are disabled, the secondary helper releases any extra copy of the default model after use.

### Synthesis Defaults

The **Synthesis Defaults** card lets you set temperature, seed, duration adjustment, the token limit per segment, and output gain. Guidance stays at 1 for the bundled models. Hover over a setting’s label for its range and effect. **Restore defaults** resets the card. Client plugins can override individual options in a synthesis request.

### Models Folder

**Settings → Models Folder** shows the active folder. Enter an absolute path or use **Browse…** on Windows to fill the field, then select **Apply**. Browsing runs in a separate process, so clients can still request speech while the dialog is open. While you edit a different path, the active folder is shown directly below the path field. Choose the parent of `models/`. The folder must contain at least one supported Phonon pack. Keep `voices.jsonl` and `voices/` alongside `models/` to use the voice catalog and synthesize languages other than English. Speak validates checkpoint metadata and file lengths before listing the available weight formats. Unreadable or invalid voice files are omitted. An oversized voice catalog is rejected with an error in the **Models Folder** card. A failed change leaves the active folder and catalog in place.

If the startup catalog cannot be read, Settings shows the error. Use **Rescan** after repairing or adding files, or choose a different folder. **Use default** restores the plugin folder or the path supplied in `XSPEAK_MODEL_ROOT`. The helper validates the new folder first. The provider saves the confirmed path together with the synthesis profile, then activates the folder and updates the catalog. If saving fails, the previous folder stays active. An auxiliary restart uses the provider’s settings. Restart the plugin to reload edits made directly to the preferences file. Wait until client requests finish before changing folders.

### Activity and diagnostics

In **Activity**, **Recent Requests** lists the synthesis history. Open **Subscribers** to see the currently enabled plugins that have had a synthesis request accepted since the provider was enabled. Each history card shows the delivery mode and the request status. Green marks successful requests, red marks errors and interruptions, and gray marks cancellations. Click anywhere on a card or activate its heading with the keyboard to expand or collapse its timings, delivered audio, and error details.

The provider’s **Diagnostics** tab shows the plugin, X-Plane, SDK, Phonon and helper versions, ABI, effective CPU threads, engine RAM, engine and model state, the weight format of each loaded model, PCM format, settings storage status, and up to eight recent incidents. **Last Test Timings** shows the last successful synthesis started with **Listen** in the **Test** tab during the current session. It lists the model and weight format used, the queue wait, and the engine measurements for preparation and loading, the first audio block, and total synthesis time. **Copy diagnostics** writes these fields, any recorded test timings, and incident codes to the system clipboard. On Linux the clipboard button uses `wl-copy` on Wayland or `xclip` on X11. The separate **X-Speech Speak Diagnostic** plugin serves as a test client for both audio delivery modes.

## Integrate a client plugin

The XPLM module exposes C ABI v1 over the X-Plane plugin messages `XSPEAK_MESSAGE_REQUEST` (`0x58535011`) and `XSPEAK_MESSAGE_EVENT` (`0x58535012`). The diagnostic client registers as `wiksa.x-speech-speak-diagnostic`. Each helper keeps one model and up to two voices loaded, synthesizes audio off the simulator's main thread, and sends PCM to the module over a private channel. The provider queues up to eight requests and dispatches eligible requests to the available helpers.

- Include [xspeech_speak.h](include/xspeech_speak.h) and look up `wiksa.x-speech-speak` from an XPLM callback. Zero-initialize the request, then set `version = XSPEAK_ABI_VERSION` (1), `struct_size = sizeof(XSpeakRequest)`, `operation`, and `status = XSPEAK_UNAVAILABLE` before sending `XSPEAK_MESSAGE_REQUEST`. The provider returns `XSPEAK_BAD_ABI` for an unsupported version or an undersized request when the caller supplies the status field. `GET_STATUS` returns the service state and `GET_CAPABILITIES` returns the JSON catalog. Call `GET_CAPABILITIES` without a buffer first to get the required size, including the terminating NUL.
- `SPEAK` takes UTF-8 text and returns a request ID. The client can select the model, language, and voice ID. Model overrides require the user's permission. `GET_CAPABILITIES` reports `default_model`, `allow_secondary_model`, and `weight_format`. A model's `available` field reflects availability in the configured weight format. The option mask overrides temperature, seed, guidance when supported by the model, speaking rate via `duration_delta`, the token limit per segment, and gain in dB. Options left unset use the synthesis defaults. French and Spanish require the multilingual model and an installed voice in the requested language. Requests for an unavailable voice or language return `XSPEAK_INCOMPATIBLE` before entering the queue. Each model lists `available_languages` for the configured weight format. `default_speech_ready` also checks the effective default language and voice.
- `GET_CAPABILITIES` includes `default_radio_profile` (`"sera"` or `"faa"`), `default_language`, and `default_voice` (a voice ID or `"default"` for automatic voice selection). Its `synthesis_defaults` object reports `temperature`, `seed`, `guidance`, `duration_delta`, `max_tokens_per_chunk`, and `gain_db`. These are the provider's current settings. Request overrides can change the effective selection.
- `default_model_ready` indicates whether an available helper can serve the configured default model at the selected weight format. A helper on standby can wake to serve it. The flag is independent of queue capacity. A degraded service can return `ready = 1` with `default_model_ready = false` when only requests for an alternate model can run.
- In **streaming mode**, `AUDIO` events deliver ordered PCM chunks per request on X-Plane’s flight loop. Speak spreads a backlog over successive frames and alternates between helpers when both have audio ready. In **complete mode**, one `AUDIO` event delivers the entire buffer after successful synthesis. Both modes return mono `float32` PCM at 24 kHz, followed by a `DONE` event. Events from simultaneous syntheses can interleave. Use `request_id` to route them and copy any samples needed after the callback returns.
- Each client may set its own deadline from request acceptance, including time in the queue, and send `CANCEL` if the result is no longer useful. The provider uses the engine timeouts from Settings for each synthesis. When a synthesis times out, its request ends with `XSPEAK_TIMEOUT` and the affected helper restarts. Pending requests for the primary helper receive `XSPEAK_ENGINE_LOST` if it fails. An already received terminal result remains valid after the helper disconnects. The secondary helper can finish its active synthesis during an outage. While its catalog matches the last one confirmed by the primary helper, it can accept new requests for an allowed alternate model. It can also accept the default model when two syntheses are enabled. In this case `GET_STATUS` reports readiness for eligible requests. If recovery changes the active folder or its catalog, the secondary finishes its current synthesis and loads the confirmed catalog before starting more work. A queued request whose model disappeared receives a single `XSPEAK_DONE` with `XSPEAK_MODEL_UNAVAILABLE`.
- `CANCEL` applies to requests from the same client. After it returns `XSPEAK_OK`, the provider discards any undelivered audio for that request and still sends a terminal `DONE`. If the helper fails to acknowledge the cancellation before the timeout, the request ends with `XSPEAK_CANCELLED` and the affected helper restarts. If a stream fails after delivering some audio, its terminal event reports the failure. Each request accepts up to 8 KiB of valid UTF-8 text and produces up to 60 seconds of PCM. Exceeding the audio duration or delivery limit ends only the affected request with `XSPEAK_OUTPUT_LIMIT`. Complete delivery publishes audio only on success.

Set `request.radio_profile` to `XSPEAK_SERA` or `XSPEAK_FAA` to override the user's selection for one request. Zero (`XSPEAK_DEFAULT_RADIO_PROFILE`) inherits the saved selection, which defaults to SERA. `GET_CAPABILITIES` lists the supported profiles under `radio_profiles`. Radio profile, voice, and audio delivery can be selected independently.

### Aviation pronunciation

Use inline tags such as `maintain {speed:150} knots` and `flight level {flight_level:150}` to request radio pronunciation in English, French, and Spanish. Plain text uses standard normalization and the client's lexicon. To annotate existing text, set `annotations` and `annotation_count` on the request. Each `XSpeakAnnotation` supplies an inclusive start and exclusive end in UTF-8 bytes, plus a kind from `XSpeakValueKind`. For example, `{0, 3, XSPEAK_HEADING}` marks all three bytes of `150` as a heading.

Inline tags expand to the spoken value. Supply the surrounding phrase and units in the template, for example `Turn heading {heading:150}`. Range annotations for values such as headings and flight levels still include their label. Tags and annotations take priority over lexical rules. Use doubled braces to escape literal braces. Unknown tags and invalid values fail before audio generation. Tag names are case-sensitive and use underscores, as in `{flight_level:150}`. `GET_CAPABILITIES` reports `aviation_tags: 2` for this tag set.

| Tag examples | Input |
| --- | --- |
| `{number:150}`, `{digits:0150}`, `{decimal:0.82}` | Ordinary signed integer (up to nine digits), individual digits, or signed radio decimal |
| `{icao:LFPG}`, `{registration:F-GABC}`, `{callsign:Speedbird 150A}` | Phonetic spelling, registration, or spoken operator followed by a flight number and optional letter suffix |
| `{spell:ILS}` | Ordinary letter and digit names in the voice language, such as “i elle esse” in French. Accepts A–Z, digits, spaces, hyphens, and Ñ in Spanish. |
| `{runway:09L}`, `{heading:150}`, `{flight_level:200}`, `{altitude:3400}`, `{speed:300}` | Runway designator, heading in degrees, flight level, altitude, and indicated airspeed in knots |
| `{wind:230/12G25}`, `{wind:VRB/03}`, `{wind:CALM}` | Direction and speed, with an optional gust after `G`, variable direction, or calm |
| `{frequency:118.050}`, `{qnh:993}`, `{qnh:29.92}`, `{squawk:2400}` | VHF COM channel, altimeter setting in hPa for SERA or inHg for FAA, and four-digit octal code |
| `{visibility:1000}`, `{rvr:600}`, `{cloud_height:2200}`, `{radio_number:-5}` | Whole-number visibility, runway visual range, cloud height, or a general signed radio integer |
| `{clock:10}`, `{time:14:05}`, `{time:05}` | Relative traffic bearing, full UTC time, or UTC minutes when the hour is clear |

With SERA, `{speed:300}` reads “tree hundred” and `{frequency:118.050}` reads “one one eight decimal zero fife zero” in English. With FAA, they read “tree zero zero” and “one one eight point zero fife”. FAA frequencies use at most two digits after the point, so `{frequency:135.275}` ends in “point two seven”. FAA headings accept zero as north and speak it as “tree six zero”. The profile formats the tagged values. The client provides the message wording and chooses the local units and call sign. [EASA SERA.14035](https://www.easa.europa.eu/en/document-library/easy-access-rules/online-publications/easy-access-rules-standardised-european?erules-id=ERULES-1963177438-9832) · [FAA AIM §4-2](https://www.faa.gov/air_traffic/publications/aim_html/chap4_section_2.html)

## Build and test

Install CMake 3.24 or later, a C++17 compiler, Rust 1.95, and Python 3.11 or later. CMake verifies the C++ dependency archives, and Cargo resolves dependencies from `Cargo.lock`.

```sh
cmake -S . -B build/dev -DCMAKE_BUILD_TYPE=Release -DXSPEAK_TEST_MODELS="/path/to/Phonon"
cmake --build build/dev --config Release
ctest --test-dir build/dev -C Release --output-on-failure
cargo test --locked
```

The Phonon test directory contains `models/phonon-31m-en`, `models/phonon-40m-en`, `models/phonon-40m-multilingual`, `voices.jsonl`, and `voices/`. Each model directory contains `config.json`, `tokenizer.json`, `default-voice.safetensors`, and the Q8 or Safetensors weights. Set `XSPEAK_MODEL_ROOT` to use this directory as the default models folder with a development build in X-Plane.

The CI workflow uses the public 31M model for the service integration test and SDK host on each target. The SDK host loads both plugins and exercises the C ABI and both audio delivery modes. The service fault tests simulate interrupted and overlapping saves, slow or inaccessible storage, malformed replies, audio delivery limits, an incompatible helper, a terminal reply followed by a disconnect, and two simultaneous audio bursts.

The compiled helper, `xspeak-engine` (`xspeak-engine.exe` on Windows), accepts `--version`, `prepare LANGUAGE TEXT` using SERA, and `check PHONON_DIR REQUEST.json OUTPUT.wav`. A test request contains `text` and an optional `options` object with fields such as `model`, `language`, `voice`, and `radio_profile` (`"sera"` or `"faa"`).

### Package a build

```sh
cmake --install build/dev --config Release --prefix build/stage
python3 packaging/rust_notices.py build/stage/licenses/rust
python3 packaging/assets.py build/model-assets
python3 packaging/release.py build/stage build/model-assets linux-x86-64 dist
```

The asset check runs offline. To populate the asset directory, run `packaging/assets.py` with `--fetch`. For the two 40M models, supply `--token-file` with a token whose account already has access. The packaging script supports `linux-x86-64`, `windows-x86-64`, `macos-arm64`, and `macos-x86-64`. It checks the executable format and architecture of both modules and the helper against that target. Keep all three binaries and `build-manifest.json` from the same CMake build. The script checks their hashes and the helper’s source fingerprint before packaging. It requires the staged version to match `Cargo.toml`, uses that version in the ZIP filename, and writes a SHA-256 checksum next to it.

## Licenses

X-Speech Speak is released under the [MIT License](LICENSE). Each model and dependency retains its own license. Packages include the Gradium notices, license texts, and an asset manifest with revisions and SHA-256 checksums. The 40M models are for noncommercial use. Check Gradium's access conditions for those models before distributing a package that includes them.

## Author

Created and maintained by **wiksa**.

Development assisted by OpenAI Codex.
