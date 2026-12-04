#include "service.hpp"

#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <thread>

using namespace xspeak;
using namespace std::chrono_literals;

void require(bool condition, const char* message) {
    if (!condition) { std::cerr << message << '\n'; std::exit(1); }
}

void write_oversized_catalog(const fs::path& root, const fs::path& voice) {
    fs::create_directories(root / "voices");
    std::ofstream catalog(root / "voices.jsonl");
    for (unsigned index = 0; index < 220; ++index) {
        const auto id = "large-" + std::to_string(index);
        const auto filename = "voices/" + id + ".safetensors";
        fs::copy_file(voice, root / filename, fs::copy_options::overwrite_existing);
        catalog << Json{{"voice_id", id}, {"filename", filename}, {"language", "en"},
                        {"locale", "en"}, {"name", std::string(120, '\x01')}} << '\n';
    }
}

void test_models_folder(const fs::path& engine, const fs::path& model_assets) {
    const auto scratch = fs::temp_directory_path() / ("xspeak-models-" +
        std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    require(fs::create_directory(scratch), "Could not create folder fixture");
    const auto preferences = scratch / "preferences.json";
    std::ofstream(scratch / "voices.jsonl") << "incomplete entry";
    const auto wait_for = [](auto predicate, const char* message) {
        const auto deadline = std::chrono::steady_clock::now() + 10s;
        while (!predicate() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(5ms);
        require(predicate(), message);
    };
    {
        const auto executable = scratch / engine.filename();
        Service service(executable, model_assets);
        wait_for([&] { return service.engine_status().failure == EngineFailure::Launch; },
            "Missing helper did not report a launch failure");
        std::this_thread::sleep_for(1200ms);
        require(!service.ready() && service.recent_incidents().size() == 1,
            "Automatic retries duplicated the launch incident");
        const auto staged = scratch / "helper-staged";
        fs::copy_file(engine, staged);
        fs::rename(staged, executable);
        wait_for([&] { return service.ready(); }, "Service did not recover after the helper was restored");
        require(service.engine_status().failure == EngineFailure::None, "Launch error persisted after recovery");
    }
    const auto oversized = scratch / "oversized";
    const auto model = oversized / "models/phonon-31m-en";
    const auto asset_model = model_assets / "models/phonon-31m-en";
    fs::create_directories(model.parent_path());
    fs::copy(asset_model, model, fs::copy_options::recursive);
    const auto voice = asset_model / "default-voice.safetensors";
    write_oversized_catalog(oversized, voice);
    {
        Service service(engine, oversized);
        wait_for([&] { return service.ready(); }, "Oversized initial catalog blocked the handshake");
        require(service.catalog().at("voices").empty() && !service.models_folder().error.empty(),
            "Oversized initial catalog did not keep folder controls available");
    }
    {
        Service service(engine, scratch, preferences, 150ms);
        wait_for([&] { return service.ready(); }, "Folder fixture did not start");
        require(service.models_folder().path == scratch.u8string(), "Wrong initial models folder");
        auto change = [&](ModelsAction action, const fs::path& path = {}) {
            require(service.configure_models(action, path.u8string()) == XSPEAK_OK, "Folder change rejected");
            wait_for([&] { return !service.models_folder().pending; }, "Folder change did not finish");
        };
        require(!service.models_folder().error.empty(), "Unreadable catalog did not report an error");
        fs::remove(scratch / "voices.jsonl");
        change(ModelsAction::Apply, scratch / "missing");
        require(service.models_folder().path == scratch.u8string() &&
            !service.models_folder().error.empty(), "Invalid folder replaced the active folder");
        change(ModelsAction::Apply, model_assets);
        require(service.models_folder().path == model_assets.u8string() &&
            service.models_folder().error.empty(), "Valid folder not applied");
        const auto before_rejection = service.catalog_revision();
        const auto original_catalog = service.catalog();
        change(ModelsAction::Apply, oversized);
        require(service.models_folder().path == model_assets.u8string() && !service.models_folder().error.empty() &&
            service.catalog_revision() == before_rejection && service.catalog() == original_catalog,
            "Oversized custom catalog replaced a working folder");
        const auto corrupt = scratch / "truncated";
        const auto bad_model = corrupt / "models/phonon-31m-en";
        fs::create_directories(bad_model);
        for (const auto* name : {"config.json", "tokenizer.json", "default-voice.safetensors"})
            fs::copy_file(asset_model / name, bad_model / name);
        const auto weights = bad_model / "model.q8.gguf";
        {
            std::ifstream input(asset_model / weights.filename(), std::ios::binary);
            std::string prefix(64 * 1024, '\0');
            input.read(prefix.data(), prefix.size());
            std::ofstream(weights, std::ios::binary).write(prefix.data(), input.gcount());
        }
        change(ModelsAction::Apply, corrupt);
        require(service.catalog() == original_catalog && service.models_folder().path == model_assets.u8string() &&
            service.models_folder().error.find("model.q8.gguf") != std::string::npos,
            "Truncated weights replaced a working folder or lacked a file-specific error");
        std::ifstream saved(preferences);
        require(Json::parse(saved).at("model_root") == model_assets.u8string(), "Truncated weights changed the saved folder");
        saved.close();

        const auto previous = service.catalog_revision();
        change(ModelsAction::Rescan);
        require(service.catalog_revision() > previous, "Rescan did not refresh the catalog");
        service.save_profile({{"radio_profile","faa"}, {"model_load","activation"},
                              {"model_unload","inactivity"}, {"model_idle_minutes",12}});
        wait_for([&] {
            std::ifstream file(preferences);
            const auto saved = Json::parse(file, nullptr, false);
            return saved.is_object() && saved.value("radio_profile", "") == "faa" &&
                saved.value("model_root", "") == model_assets.u8string();
        }, "Saving preferences lost the models folder");
        const auto revision_before_sleep = service.catalog_revision();
        std::this_thread::sleep_for(500ms);
        require(service.ready() && service.catalog_revision() == revision_before_sleep, "Idle catalog became unavailable");
        {
            std::ifstream file(preferences);
            auto saved = Json::parse(file);
            file.close();
            saved["radio_profile"] = "sera";
            std::ofstream(preferences) << saved;
        }
        std::uint64_t id = 0;
        require(service.submit(-1, "{frequency:118.050}", {{"model","phonon-31m-en"}}, XSPEAK_COMPLETE, id,
            SynthesisMode::PrepareOnly) == XSPEAK_OK,
            "Model in the new folder cannot be selected");
        bool previewed = false;
        wait_for([&] {
            for (const auto& event : service.drain()) {
                require(event.id == id && event.kind == preview_event && event.status == XSPEAK_OK,
                    "New folder did not serve the request");
                previewed = true;
            }
            return previewed;
        }, "No response from the new models folder");
        const auto restored = service.profile();
        require(restored.value("radio_profile", "") == "faa", "Waking the helper replaced the provider profile");
        require(restored.value("model_load", "") == "activation" &&
            restored.value("model_unload", "") == "inactivity" &&
            restored.value("model_idle_minutes", 0) == 12, "Worker lost model lifecycle preferences on wake");
        require(service.catalog_revision() == revision_before_sleep, "Wake needlessly invalidated the cached catalog");
    }
    {
        Service service(engine, scratch, preferences);
        wait_for([&] { return service.ready(); }, "Folder fixture did not restart");
        require(service.models_folder().path == model_assets.u8string(), "Models folder lost after restart");
        require(service.profile().value("model_idle_minutes", 0) == 12 &&
            service.profile().value("radio_profile", "") == "sera", "Provider did not reload settings on restart");
        require(service.configure_models(ModelsAction::Default) == XSPEAK_OK, "Default folder rejected");
        wait_for([&] { return !service.models_folder().pending; }, "Default folder reset did not finish");
        require(service.models_folder().path == scratch.u8string(), "Wrong reset folder");
        std::ifstream file(preferences);
        const auto saved = Json::parse(file);
        require(!saved.contains("model_root") && saved.value("radio_profile", "") == "sera",
            "Resetting the folder lost other preferences");
    }
    {
        fs::remove(oversized / "voices.jsonl");
        Service service(engine, oversized, preferences);
        wait_for([&] { return service.ready(); }, "Rescan fixture did not start");
        const auto original_catalog = service.catalog();
        const auto before_rescan = service.catalog_revision();
        write_oversized_catalog(oversized, voice);
        require(service.configure_models(ModelsAction::Rescan) == XSPEAK_OK, "Rescan probe was rejected");
        wait_for([&] { return !service.models_folder().pending; }, "Oversized rescan did not finish");
        require(!service.models_folder().error.empty() && service.catalog() == original_catalog &&
            service.catalog_revision() == before_rescan, "Oversized rescan replaced the working catalog");
    }
    {
        std::ofstream(preferences) << Json{{"model_root", oversized.u8string()}, {"radio_profile", "faa"},
                                          {"temperature", "broken"}};
        Service service(engine, model_assets, preferences);
        wait_for([&] { return service.ready(); }, "Oversized saved catalog blocked the handshake");
        require(service.models_folder().path == model_assets.u8string() && !service.models_folder().error.empty() &&
            service.profile().value("radio_profile", "") == "faa",
            "Invalid saved catalog did not fall back without losing other preferences");
        std::ifstream file(preferences);
        require(Json::parse(file).value("model_root", "") == oversized.u8string(),
            "Fallback silently rewrote the saved models directory");
    }
    {
        auto journal = preferences;
        journal += ".pending";
        std::ofstream(journal) << Json{{"radio_profile", "sera"}};
        Service service(engine, model_assets, preferences);
        wait_for([&] { return service.ready() && !fs::exists(journal); }, "Old journal was not recovered");
        require(service.profile().value("radio_profile", "") == "sera" &&
            service.profile().value("model_root", "") == oversized.u8string() &&
            service.models_folder().path == model_assets.u8string(), "Journal replay lost the configured folder");
    }
    fs::remove_all(scratch);
}

void test_engine_pool(const fs::path& engine, const fs::path& model_assets) {
    EnginePool pool(engine, model_assets, {}, Json::object(), EngineMode::Enabled, {1, 16}, 2);
    pool.set_synthesis_timeouts({20, 12});
    pool.set_idle_timeout(std::nullopt);
    const auto wait_for = [&](auto visit, auto done, const char* failure) {
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (std::chrono::steady_clock::now() < deadline) {
            for (const auto& event : pool.drain()) visit(event);
            if (done()) return;
            std::this_thread::sleep_for(5ms);
        }
        require(false, failure);
    };
    const auto ignore = [](const Event&) {};
    wait_for(ignore, [&] { return pool.ready(); }, "No engine pool catalog");
    const auto started = pool.engine_status();
    require(started.threads == 1 && started.cache && started.cache->budget_mib == 16 && started.cache->helpers == 1,
        "The primary helper did not apply its own thread and cache settings");
    const auto installed = pool.installed_catalog();
    const auto has_variant = [&](const std::string& model, const std::string& format) {
        for (const auto& entry : installed.at("models"))
            if (entry.at("id") == model) return model_has_format(entry, format);
        return false;
    };
    const Json primary{{"model", "phonon-31m-en"}, {"language", "en"}};
    const bool two_models = has_variant("phonon-40m-en", "q8");
    const Json other{{"model", two_models ? "phonon-40m-en" : "phonon-31m-en"}, {"language", "en"}};
    ModelPolicy policy{"phonon-31m-en", "q8", false, std::nullopt};
    pool.set_model_policy(policy);
    std::uint64_t rejected = 0;
    if (two_models)
        require(pool.submit(1, "A second model.", other, XSPEAK_STREAM, rejected) == XSPEAK_MODEL_UNAVAILABLE,
            "A client loaded a secondary model without permission");
    if (!has_variant(policy.default_model, "safetensors")) {
        policy.weight_format = "safetensors";
        pool.set_model_policy(policy);
        require(pool.submit(1, "Missing weights.", primary, XSPEAK_STREAM, rejected) == XSPEAK_MODEL_UNAVAILABLE,
            "The engine pool substituted a different weight format");
        policy.weight_format = "q8";
    }
    policy.allow_secondary = true;
    pool.set_model_policy(policy);
    require(pool.catalog().at("allow_secondary_model") == true && pool.engine_status().synthesis_limit == 2,
        "The engine pool did not publish its effective policy");
    std::string long_text;
    for (int i = 0; i < 10; ++i) long_text += "The cabin is now ready. ";
    std::uint64_t first = 0, second = 0;
    require(pool.submit(1, long_text, primary, XSPEAK_STREAM, first) == XSPEAK_OK &&
        pool.submit(1, "Ready.", other, XSPEAK_COMPLETE, second) == XSPEAK_OK && first != second,
        "Could not queue two distinct syntheses");
    bool first_done = false, second_done = false, second_overtook_first = false;
    std::uint64_t first_samples = 0, second_samples = 0;
    wait_for([&](const Event& event) {
        require(event.client == 1 && (event.id == first || event.id == second), "Invalid engine pool routing");
        if (event.kind == XSPEAK_AUDIO) {
            auto& samples = event.id == first ? first_samples : second_samples;
            require(event.offset == samples && !event.samples.empty(), "Engine pool delivered invalid PCM offsets");
            samples += event.samples.size();
        } else if (event.kind == XSPEAK_DONE) {
            require(event.status == XSPEAK_OK && event.stats.value("weight_format", "") == "q8",
                "A simultaneous synthesis failed or used the wrong weight format");
            if (event.id == first) first_done = true;
            else {
                second_done = true;
                second_overtook_first = !first_done;
            }
        }
    }, [&] { return first_done && second_done; }, "The simultaneous syntheses did not finish");
    require(first_samples && second_samples && second_overtook_first, "The two syntheses ran sequentially");
    const auto primary_status = pool.model_status();
    const auto secondary_status = pool.secondary_model_status();
    require(primary_status.loaded_model == primary.at("model") && primary_status.weight_format == "q8" &&
        secondary_status.loaded_model == other.at("model") && secondary_status.weight_format == "q8",
        "Helpers did not report their loaded models and weight formats independently");
    const auto cache = pool.engine_status().cache;
    require(cache && cache->budget_mib == 16 && cache->helpers == 2 &&
        cache->used_bytes <= 32 * 1024 * 1024, "The two helpers did not report cache usage within their combined budget");
    pool.request_engine_memory_sample();
    wait_for(ignore, [&] { return pool.engine_status().resident_bytes.value_or(0) > 0; },
        "Could not read pool memory");

    require(pool.submit(1, long_text, primary, XSPEAK_STREAM, first) == XSPEAK_OK &&
        pool.submit(2, long_text, other, XSPEAK_STREAM, second) == XSPEAK_OK,
        "Could not queue a concurrent cancellation test");
    first_done = second_done = false;
    bool cancelled = false;
    wait_for([&](const Event& event) {
        if (event.id == second && event.kind == XSPEAK_AUDIO && !cancelled) {
            require(pool.cancel(1, second) == XSPEAK_NOT_FOUND && pool.cancel(2, second) == XSPEAK_OK,
                "Cancellation did not respect engine-pool ownership");
            cancelled = true;
        }
        if (event.kind != XSPEAK_DONE) return;
        if (event.id == first) {
            require(event.status == XSPEAK_OK, "Secondary cancellation interrupted the primary synthesis");
            first_done = true;
        } else if (event.id == second) {
            require(event.status == XSPEAK_CANCELLED, "Secondary synthesis ignored cancellation");
            second_done = true;
        }
    }, [&] { return first_done && second_done; }, "Concurrent cancellation did not finish");

    policy.secondary_idle = 0ms;
    pool.set_model_policy(policy);
    wait_for(ignore, [&] { return pool.secondary_model_status().state == ModelState::Unloaded; },
        "The secondary model was not released after use");
    require(pool.model_status().loaded_model == primary.at("model"), "Releasing the secondary model changed the primary");
    pool.set_synthesis_limit(1);
    pool.set_helper_settings({1, 0});
    require(pool.engine_status().cache && pool.engine_status().cache->budget_mib == 16,
        "The running helper applied the new cache budget before restart");
    require(pool.restart_engine(), "Could not restart the engine pool");
    wait_for(ignore, [&] { return pool.ready(); }, "Engine pool did not restart");
    const auto restarted = pool.engine_status();
    require(restarted.synthesis_limit == 1 && restarted.cache && restarted.cache->budget_mib == 0,
        "Restart did not apply the sequential limit and disabled cache");
    if (two_models) {
        policy.secondary_idle = 200ms;
        pool.set_model_policy(policy);
        require(pool.submit(1, "Ready.", other, XSPEAK_COMPLETE, second) == XSPEAK_OK,
            "Serial mode could not accept a secondary model");
        second_done = false;
        wait_for([&](const Event& event) {
            if (event.id == second && event.kind == XSPEAK_DONE) {
                require(event.status == XSPEAK_OK, "Serial mode could not synthesize the secondary model");
                second_done = true;
            }
        }, [&] { return second_done; }, "Secondary synthesis never ended in serial mode");
        require(pool.secondary_model_status().state == ModelState::Ready, "Secondary model was not retained on completion");
        const auto uncached = pool.engine_status().cache;
        require(uncached && uncached->helpers == 2 && uncached->budget_mib == 0 && uncached->used_bytes == 0,
            "The secondary helper did not inherit the disabled cache");
        wait_for(ignore, [&] { return pool.secondary_model_status().state == ModelState::Unloaded; },
            "Secondary model did not unload after inactivity");
    }
}

int main(int argc, char** argv) {
    require(argc == 3, "Expected engine and model root");
    Service service(fs::u8path(argv[1]), fs::u8path(argv[2]));
    const auto startup = std::chrono::steady_clock::now() + 15s;
    while (!service.ready() && std::chrono::steady_clock::now() < startup) std::this_thread::sleep_for(5ms);
    require(service.ready(), "Worker did not become ready");
    const auto catalog = service.catalog();
    require(catalog.at("models").size() == 3, "Wrong model catalog");
    require(catalog.at("radio_profiles") == Json::array({"sera","faa"}), "Missing radio profiles");
    require(catalog.at("aviation_tags") == 2, "Spelling capability missing");
    const auto& limits = catalog.at("limits");
    const auto match_limit = [&](const char* name, auto range) {
        require(limits.at(name) == Json::array({range.minimum, range.maximum}),
            "Public synthesis limits differ from the helper limits");
    };
    match_limit("temperature", synthesis_limits::temperature);
    match_limit("guidance", synthesis_limits::guidance);
    match_limit("duration_delta", synthesis_limits::duration);
    match_limit("max_tokens_per_chunk", synthesis_limits::tokens);
    match_limit("gain_db", synthesis_limits::gain);
    std::uint64_t unsupported = 0;
    require(service.submit(1, "hello", {{"model","phonon-31m-en"},{"guidance",2.}}, XSPEAK_COMPLETE, unsupported) == XSPEAK_INCOMPATIBLE,
            "Unsupported guidance was accepted");

    std::uint64_t streamed = 0, completed = 0, cancelled = 0;
    const std::string words = "Runway {runway:09L}, heading {heading:270}.";
    const Json options = {{"model","phonon-31m-en"},{"temperature",0.3},{"seed",42}};
    require(service.submit(10, words, options, XSPEAK_STREAM, streamed) == XSPEAK_OK, "Stream not accepted");
    require(service.submit(20, words, options, XSPEAK_COMPLETE, completed) == XSPEAK_OK, "Complete not accepted");
    require(service.submit(20, words, options, XSPEAK_STREAM, cancelled) == XSPEAK_OK, "Cancellation request not accepted");
    require(service.cancel(10, cancelled) == XSPEAK_NOT_FOUND, "Cancellation from wrong owner");
    require(service.cancel(20, cancelled) == XSPEAK_OK, "Cancellation failed");
    require(service.submit(40, words, {{"model","phonon-31m-en"},{"language","fr"}}, XSPEAK_STREAM, cancelled) == XSPEAK_INCOMPATIBLE,
            "French request accepted on the 40M English preset");

    std::map<std::uint64_t, std::vector<float>> pcm;
    std::map<std::uint64_t, int> chunks, statuses;
    std::map<std::uint64_t, double> queue_ms;
    const auto timeout = std::chrono::steady_clock::now() + 90s;
    while (statuses.size() < 3 && std::chrono::steady_clock::now() < timeout) {
        for (auto& event : service.drain()) {
            require(event.client == (event.id == streamed ? 10 : 20), "Foreign event received");
            if (event.kind == XSPEAK_AUDIO) {
                auto& audio = pcm[event.id];
                require(!statuses.count(event.id) && audio.size() == event.offset, "Audio out of order");
                audio.insert(audio.end(), event.samples.begin(), event.samples.end());
                ++chunks[event.id];
            } else if (event.kind == XSPEAK_DONE) {
                require(statuses.emplace(event.id, event.status).second, "Duplicate result");
                queue_ms.emplace(event.id, event.queue_ms);
                if (event.status == XSPEAK_OK) {
                    const auto setup = event.stats.value("setup_ms", -1.);
                    const auto first = event.stats.value("first_ms", -1.);
                    const auto total = event.stats.value("total_ms", -1.);
                    require(setup >= 0. && first >= setup && total >= first &&
                        event.stats.value("model", "") == options.at("model") &&
                        event.stats.value("weight_format", "") == "q8",
                        "A successful synthesis did not report its engine timings and model");
                }
                if (event.status != XSPEAK_OK && event.status != XSPEAK_CANCELLED) std::cerr << event.detail << '\n';
            }
        }
        std::this_thread::sleep_for(4ms);
    }
    require(statuses.size() == 3 && statuses.at(streamed) == XSPEAK_OK &&
        statuses.at(completed) == XSPEAK_OK && statuses.at(cancelled) == XSPEAK_CANCELLED, "Wrong terminal results");
    require(chunks.at(streamed) > 1 && chunks.at(completed) == 1 && !chunks.count(cancelled), "Wrong chunk counts");
    require(queue_ms.at(streamed) >= 0. && queue_ms.at(completed) > queue_ms.at(streamed) &&
        queue_ms.at(cancelled) >= 0., "Missing or invalid queue timings");
    require(pcm.at(streamed).size() == pcm.at(completed).size(), "PCM lengths differ");
    double error = 0., energy = 0.;
    for (std::size_t index = 0; index < pcm.at(streamed).size(); ++index) {
        const auto reference = double(pcm.at(streamed)[index]);
        const auto delta = reference - double(pcm.at(completed)[index]);
        error += delta * delta;
        energy += reference * reference;
    }
    std::cout << "Relative PCM squared error: " << error / energy << '\n';
    require(energy > 0. && error <= energy * 0.0001, "PCM modes are not equivalent");
    std::string long_text;
    for (int i = 0; i < 16; ++i) long_text += "Hold short runway zero nine left. ";
    std::uint64_t interrupted = 0;
    require(service.submit(10, long_text, options, XSPEAK_STREAM, interrupted) == XSPEAK_OK,
        "Long request not accepted");
    bool terminal = false, heard = false;
    const auto cancel_deadline = std::chrono::steady_clock::now() + 10s;
    while (!terminal && std::chrono::steady_clock::now() < cancel_deadline) {
        for (const auto& event : service.drain()) {
            require(event.id == interrupted && event.client == 10 && !terminal, "Unexpected interrupted event");
            if (event.kind == XSPEAK_AUDIO && !heard) {
                heard = true;
                require(service.cancel(10, interrupted) == XSPEAK_OK, "Active cancellation failed");
            } else if (event.kind == XSPEAK_DONE) {
                require(event.status == XSPEAK_CANCELLED && event.queue_ms >= 0., "Active request did not cancel");
                terminal = true;
            }
        }
        std::this_thread::sleep_for(4ms);
    }
    require(heard && terminal, "Active request never reached a cancelled terminal state");
    std::cout << "Two clients, queued and active cancellation, and PCM equivalence verified\n";

    const std::string tagged = "{speed:300}";
    XSpeakRequest radio{};
    radio.version = XSPEAK_ABI_VERSION;
    radio.struct_size = sizeof(radio);
    radio.operation = XSPEAK_SPEAK;
    radio.text = {tagged.data(), std::uint32_t(tagged.size())};
    radio.radio_profile = 99;
    require(service.request(-1, radio, options) == XSPEAK_BAD_REQUEST, "Invalid radio profile accepted");

    auto faa_default = options;
    faa_default["radio_profile"] = "faa";
    std::map<std::uint64_t, std::string> expected;
    auto submit_radio = [&](const Json& defaults, const char* prepared) {
        require(service.request(-1, radio, defaults, SynthesisMode::SpeakWithPreparedText) == XSPEAK_OK,
            "Radio request rejected");
        expected.emplace(radio.request_id, prepared);
    };
    radio.struct_size = offsetof(XSpeakRequest, radio_profile);
    require(service.request(-1, radio, faa_default) == XSPEAK_BAD_ABI, "Short radio request accepted");
    radio.struct_size = sizeof(radio);
    radio.radio_profile = XSPEAK_DEFAULT_RADIO_PROFILE;
    submit_radio(options, "tree hundred");
    submit_radio(faa_default, "tree zero zero");
    radio.radio_profile = XSPEAK_SERA;
    submit_radio(faa_default, "tree hundred");
    radio.radio_profile = XSPEAK_FAA;
    submit_radio(options, "tree zero zero");

    const XSpeakAnnotation heading{0, 3, XSPEAK_HEADING};
    radio.text = {"150", 3};
    radio.annotations = &heading;
    radio.annotation_count = 1;
    submit_radio(options, "heading one fife zero");

    const XSpeakAnnotation letters{0, 3, XSPEAK_SPELL};
    radio.text = {"ILS", 3};
    radio.annotations = &letters;
    submit_radio(options, "eye el ess");

    const auto radio_count = expected.size();
    unsigned radio_done = 0;
    const auto radio_deadline = std::chrono::steady_clock::now() + 30s;
    while (radio_done < radio_count && std::chrono::steady_clock::now() < radio_deadline) {
        for (const auto& event : service.drain()) {
            if (event.kind == prepared_event) {
                require(event.detail == expected.at(event.id), "Wrong effective radio profile");
                expected.erase(event.id);
            } else if (event.kind == XSPEAK_DONE) {
                require(event.status == XSPEAK_OK, "Radio synthesis failed");
                ++radio_done;
            }
        }
        std::this_thread::sleep_for(4ms);
    }
    require(expected.empty() && radio_done == radio_count, "Radio requests did not terminate");

    const auto check_diagnostic = [&](const char* detail) {
        std::uint64_t id = 0;
        require(service.submit(-1, "{unknown:1}", options, XSPEAK_COMPLETE, id, SynthesisMode::PrepareOnly) == XSPEAK_OK,
            "Localized preview was not accepted");
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto events = service.drain();
            if (!events.empty()) {
                require(events.size() == 1 && events.front().id == id && events.front().detail == detail,
                    "Worker did not apply the latest translation catalog");
                return;
            }
            std::this_thread::sleep_for(5ms);
        }
        require(false, "No worker diagnostic after changing the interface language");
    };
    service.set_ui_strings({{"error.tag_unknown", "Balise aéronautique inconnue : {tag}"}});
    check_diagnostic("Balise aéronautique inconnue : unknown");
    service.set_ui_strings(Json::object());
    check_diagnostic("Unknown aviation tag: unknown");
    const auto incidents = service.recent_incidents();
    require(incidents.size() >= 2 && incidents.front().source == IncidentSource::Pronunciation &&
        incidents.front().status == XSPEAK_ENGINE_ERROR, "Failed pronunciation is missing from diagnostics");

    const auto wait_model = [&](ModelState state, const char* failure) {
        const auto deadline = std::chrono::steady_clock::now() + 15s;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto model = service.model_status();
            require(model.error.empty(), model.error.c_str());
            if (model.state == state) return;
            std::this_thread::sleep_for(5ms);
        }
        require(false, failure);
    };
    const auto sample_memory = [&](std::uint64_t minimum) {
        service.request_engine_memory_sample();
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            const auto bytes = service.engine_status().resident_bytes.value_or(0);
            if (bytes > minimum) return bytes;
            std::this_thread::sleep_for(5ms);
        }
        require(false, "The service did not refresh the helper's resident memory");
        return std::uint64_t{0};
    };
    service.set_idle_timeout(0ms);
    wait_model(ModelState::Unloaded, "The current model was retained after switching to after each use");
    service.schedule_preload(options);
    wait_model(ModelState::Ready, "Activation preload did not load a model and voice");
    std::this_thread::sleep_for(150ms);
    const auto preloaded = service.model_status();
    require(preloaded.state == ModelState::Ready && preloaded.loaded_model == options.at("model").get<std::string>() &&
        preloaded.weight_format == "q8" && service.drain().empty(),
        "Preload did not retain the expected model and weight format without delivering audio");
    sample_memory(0);

    const auto check_model_queue = [&](int count, bool cold) {
        for (int i = 0; i < count; ++i) {
            std::uint64_t id = 0;
            require(service.submit(1, "The cabin is ready.", options, XSPEAK_COMPLETE, id) == XSPEAK_OK,
                "Synthesis was rejected during model lifetime test");
        }
        int done = 0;
        const auto deadline = std::chrono::steady_clock::now() + 30s;
        while (done < count && std::chrono::steady_clock::now() < deadline) {
            for (const auto& event : service.drain()) {
                if (event.kind != XSPEAK_DONE) continue;
                require(event.status == XSPEAK_OK && event.stats.at("cold") == (done == 0 && cold),
                    "Unexpected model residency across queued requests");
                ++done;
            }
            std::this_thread::sleep_for(5ms);
        }
        require(done == count, "Model lifetime requests did not terminate");
    };
    check_model_queue(2, false);
    wait_model(ModelState::Unloaded, "Model was not unloaded after the synthesis queue drained");
    require(service.ready(), "Unloading lost the catalog");
    const auto standby = service.engine_status();
    require(standby.sleeping && !standby.resident_bytes, "Standby published a resident memory sample");
    service.set_idle_timeout(std::nullopt);
    check_model_queue(1, true);
    std::this_thread::sleep_for(200ms);
    require(service.model_status().state == ModelState::Ready, "Model was unloaded in deactivation mode");
    sample_memory(0);
    require(service.set_engine_mode(EngineMode::Suspended), "Idle helper could not be suspended");
    require(!service.ready() && !service.restart_engine() &&
        service.engine_status().mode == EngineMode::Suspended &&
        !service.engine_status().resident_bytes &&
        service.model_status().state == ModelState::Unloaded, "Suspension kept the helper accessible or a model resident");
    std::uint64_t rejected = 0;
    require(service.submit(1, "The cabin is ready.", options, XSPEAK_COMPLETE, rejected) == XSPEAK_UNAVAILABLE,
        "Synthesis woke a suspended helper");
    service.set_helper_settings({1, 16});
    require(service.set_engine_mode(EngineMode::Enabled), "Suspended helper could not resume");
    auto resume_deadline = std::chrono::steady_clock::now() + 10s;
    while (!service.ready() && std::chrono::steady_clock::now() < resume_deadline)
        std::this_thread::sleep_for(5ms);
    const auto resumed = service.engine_status();
    require(resumed.ready && resumed.threads == 1 && !resumed.version.empty() && !resumed.phonon_version.empty() &&
        !resumed.resident_bytes,
        "Resumed helper did not report the configured threads and engine versions");
    const auto unloaded_bytes = sample_memory(0);
    check_model_queue(1, true);
    sample_memory(unloaded_bytes);
    const auto before_restart = service.catalog_revision();
    const auto incident_count = service.recent_incidents().size();
    require(service.engine_status().can_restart && service.restart_engine(), "Idle helper could not be restarted");
    const auto restart_deadline = std::chrono::steady_clock::now() + 10s;
    while (service.catalog_revision() == before_restart && std::chrono::steady_clock::now() < restart_deadline)
        std::this_thread::sleep_for(5ms);
    const auto restarted = service.engine_status();
    require(service.catalog_revision() > before_restart && restarted.ready && !restarted.restarting && !restarted.resident_bytes &&
        service.model_status().loaded_model.empty(), "Manual restart did not replace the helper and unload the model");
    require(service.recent_incidents().size() == incident_count && service.drain().empty(),
        "Manual restart produced spurious failures or client events");
    check_model_queue(1, true);
    service.set_idle_timeout(100ms);
    wait_model(ModelState::Unloaded, "Model was not unloaded after inactivity");

    Service disabled(fs::u8path(argv[1]), fs::u8path(argv[2]), {}, Service::default_idle_timeout,
                     Json::object(), EngineMode::Disabled);
    require(disabled.engine_status().mode == EngineMode::Disabled && !disabled.ready() &&
        disabled.submit(1, "The cabin is ready.", options, XSPEAK_COMPLETE, rejected) == XSPEAK_UNAVAILABLE,
        "Disabled helper accepted synthesis at startup");
    std::this_thread::sleep_for(100ms);
    require(disabled.catalog_revision() == 0 && disabled.recent_incidents().empty(),
        "Disabled helper tried to initialize at startup");

    test_models_folder(fs::u8path(argv[1]), fs::absolute(fs::u8path(argv[2])));
    test_engine_pool(fs::u8path(argv[1]), fs::absolute(fs::u8path(argv[2])));
}
