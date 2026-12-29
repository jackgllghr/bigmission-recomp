// The windowed game: GameSession driven at real time, the GE's draws rendered
// with Vulkan, sound through SDL, and the keyboard or a gamepad as the pad.
// Started without a disc image, it opens the launcher (ui/launcher.hpp) in
// the same window first. While playing, the menu action (Escape by default)
// pauses the game under the launcher's pause menu, whose settings apply when
// the game resumes.
//
// Everything runs on the main thread. The game runs inside GameSession::run;
// at each vblank of the guest's virtual clock the kernel calls back here, and
// the shell pumps events, presents the displayed framebuffer and waits until
// real time catches up with guest time.
#include "session.hpp"
#include "game/ability_aim.hpp"
#include "save_state/native_state.hpp"
#include "psprecomp/sha256.hpp"
#include "game_identity.hpp"
#include "install/game_builder.hpp"
#include "install/toolchain.hpp"
#include "gpu/frame_interpolator.hpp"
#include "kernel/guest_clock.hpp"
#include "movie/subtitles.hpp"
#include "psprecomp/common.hpp"
#include "shell/audio_output.hpp"
#include "shell/ge_renderer.hpp"
#include "shell/hitch_trace.hpp"
#include "shell/input.hpp"
#include "shell/performance_stats.hpp"
#include "release_version.hpp"
#include "shell/presentation_clock.hpp"
#include "shell/vulkan_context.hpp"
#include "ui/launcher.hpp"
#include "ui/performance_overlay.hpp"
#include "ui/subtitles.hpp"
#include "ui/touch_overlay.hpp"
#include "ui/ui_script.hpp"

#include <SDL3/SDL.h>
#if defined(__ANDROID__)
// SDLActivity starts the port by calling SDL_main in libmain.so.
#include <SDL3/SDL_main.h>
#include <android/log.h>
#include <unistd.h>
#endif

#include <array>
#include <cstdint>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <thread>

namespace {

constexpr const char *kUsage =
    "Usage: sarusaru [--settings FILE] [--scale N] [[prepared BOOT.elf] <game ISO>]\n"
    "  Without a game ISO the launcher opens; with one the game starts at once. The ISO's\n"
    "  own executable is used unless a prepared BOOT.elf is given as well.\n"
    "  --settings FILE  settings and bindings (default: per-user settings.ini)\n"
    "  --scale N  override the file's internal resolution (1-8 times 480x272)\n"
    "  --translation-pack FILE  select an English menu texture pack for this run\n"
    "  --texture-pack DIR  use this HD texture pack for this run (none: the original textures)\n"
    "  --dump-textures DIR  write every texture the game draws to DIR, once each, as PNG\n"
    "  --env NAME=VALUE  set an environment variable below for this run (for Android, where\n"
    "    only the activity's args extra reaches the port; its output goes to logcat)\n"
    "  --version  print the launcher release version and exit\n"
    "  --print-default-settings  print the settings file template and exit\n"
    "  --install ISO  build the game from your disc without the window, as the launcher's Install does\n"
    "Alt+Enter or F11 toggles fullscreen.\n"
    "Default keys: arrows d-pad, Z circle, X cross, A square, S triangle, Q/W L/R, Enter start,\n"
    "      Backspace select, I/J/K/L analog stick, Tab (held) fast forward, Escape pause menu.\n"
    "      F5 saves a state; F8 loads it. Gamepad: Select+R1 saves, Select+L1 loads.\n"
    "Environment: SARUSARU_TRACE_HITCHES=<ms> logs every frame over ms milliseconds, split by\n"
    "  cause; SARUSARU_PRESENT_THREAD=0 presents on the game's thread (not a thread of its own);\n"
    "  SARUSARU_CAPTURE=<directory> saves the picture every SARUSARU_CAPTURE_EVERY\n"
    "  seconds of game time (default 5) as BMP files, from SARUSARU_CAPTURE_FROM seconds if set;\n"
    "  SARUSARU_INPUT scripts the pad; SARUSARU_UI_SCRIPT scripts the launcher (ui/ui_script.hpp).\n"
    "Performance overlay: [graphics] performance_overlay = off, fps, detailed or mangohud (Linux:\n"
    "  MangoHud's Vulkan layer, configured by its MangoHud.conf or MANGOHUD_CONFIG).\n";

// Real time may trail guest time by this much before pacing gives up on
// catching up (after a stall) and starts again from now.
constexpr std::uint64_t kMaxLagNs = 100'000'000u;

#include "window_icon.inc"

#if defined(__ANDROID__)
// An app has no terminal: what the port writes to stdout and stderr goes to
// the system log instead, a line at a time (adb logcat -s sarusaru).
void redirect_output_to_log() {
    static bool redirected = false;
    int ends[2];
    if (redirected || pipe(ends) != 0) return;
    redirected = true;
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    dup2(ends[1], STDOUT_FILENO);
    dup2(ends[1], STDERR_FILENO);
    close(ends[1]);
    std::thread([source = ends[0]] {
        std::string line;
        char buffer[512];
        for (ssize_t length; (length = read(source, buffer, sizeof buffer)) > 0;) {
            for (ssize_t i = 0; i < length; ++i) {
                if (buffer[i] != '\n') {
                    line += buffer[i];
                    continue;
                }
                __android_log_write(ANDROID_LOG_INFO, "sarusaru", line.c_str());
                line.clear();
            }
        }
    }).detach();
}
#endif

// Gives the window the logo, which the task bar or Dock shows. A failure only
// leaves the default icon.
void set_window_icon(SDL_Window *window) {
    SDL_IOStream *stream = SDL_IOFromConstMem(kWindowIconPng, sizeof(kWindowIconPng));
    SDL_Surface *icon = stream != nullptr ? SDL_LoadPNG_IO(stream, true) : nullptr;
    if (icon == nullptr) {
        std::cerr << "sarusaru: cannot load the window icon: " << SDL_GetError() << '\n';
        return;
    }
    SDL_SetWindowIcon(window, icon);
    SDL_DestroySurface(icon);
}

// The settings the game runs with: the file's, with the command line's
// overrides and paths relative to the settings file resolved.
struct GameOverrides {
    std::optional<std::uint32_t> scale;
    std::filesystem::path translation_pack;
    std::optional<std::filesystem::path> texture_pack;
};
sarusaru::shell::Settings game_settings(const sarusaru::shell::Settings &settings, const GameOverrides &overrides,
                                        const std::filesystem::path &settings_path) {
    sarusaru::shell::Settings game = settings;
    if (overrides.scale) game.internal_resolution = *overrides.scale;
    if (!overrides.translation_pack.empty()) {
        game.translation_language = "en";
        game.translation_pack = overrides.translation_pack;
    } else if (!game.translation_pack.empty() && game.translation_pack.is_relative()) {
        game.translation_pack = settings_path.parent_path() / game.translation_pack;
    }
    if (overrides.texture_pack)
        game.texture_pack = *overrides.texture_pack;
    else if (game.texture_pack.is_relative() && !game.texture_pack.empty())
        game.texture_pack = settings_path.parent_path() / game.texture_pack;
    return game;
}

// Plays the game in `window` until the player quits or it stops. Returns the
// exit status; a game that could not start sets `start_failure` and returns 1.
// `settings` is the file's, which the pause menu edits and saves.
int play(SDL_Window *window, sarusaru::shell::VulkanContext &vulkan, sarusaru::ui::Layer &layer,
         sarusaru::shell::Settings &settings, const std::filesystem::path &settings_path, const GameOverrides &overrides,
         const std::filesystem::path &executable, const std::filesystem::path &iso,
         const std::filesystem::path &texture_dump_directory, sarusaru::ui::UiScript *script, std::string &start_failure,
         bool mangohud_active, bool load_initial_state = false) {
    int status = 0;
    std::string error;
    // What the game runs with now; the pause menu's changes are applied to it as the game resumes.
    sarusaru::shell::Settings current = game_settings(settings, overrides, settings_path);
    std::unique_ptr<sarusaru::shell::GeRenderer> renderer;
    sarusaru::shell::AudioOutput audio;
    std::optional<sarusaru::shell::Input> input;
    input.emplace(current.controls);
    sarusaru::shell::ButtonPrompts button_prompts;
    auto prompt_device = sarusaru::ui::BindingDevice::Keyboard;
    // The on-screen controls are the PSP's own buttons, whatever the bindings,
    // labelled as the chosen prompt style's (the PSP's own for Auto or
    // Keyboard), and the game's prompts show the same until a key is pressed.
    const auto touch_bindings = sarusaru::shell::default_settings().controls;
    bool keyboard_used = false;
    const auto touch_pad_type = [&] {
        const auto style = current.prompt_style;
        if (style == sarusaru::shell::PromptStyle::Auto || style == sarusaru::shell::PromptStyle::Keyboard)
            return SDL_GAMEPAD_TYPE_PS4;
        return sarusaru::shell::resolve_prompts(style, true, SDL_GAMEPAD_TYPE_STANDARD).type;
    };
    const auto update_prompts = [&] {
        layer.set_prompt_style(current.prompt_style);
        if (current.prompt_style != sarusaru::shell::PromptStyle::Keyboard && input->touch_controls() != nullptr &&
            !keyboard_used) {
            button_prompts.configure(touch_bindings, sarusaru::ui::BindingDevice::Gamepad, touch_pad_type());
            return;
        }
        if (layer.prompt_device() == sarusaru::ui::Device::Gamepad) prompt_device = sarusaru::ui::BindingDevice::Gamepad;
        else if (layer.prompt_device() == sarusaru::ui::Device::Keyboard) prompt_device = sarusaru::ui::BindingDevice::Keyboard;
        button_prompts.configure(current.controls, prompt_device, layer.pad_type());
    };
    update_prompts();
    // 60 FPS motion shows a picture at every vblank: the game's frames and
    // those in between; 120 FPS motion shows two at each.
    bool interpolating = sarusaru::shell::interpolates(current);
    std::size_t pictures = sarusaru::shell::interpolated_pictures(current);
    sarusaru::shell::PresentationClock presentation(interpolating ? 0u : current.frame_rate);
    sarusaru::shell::Buffer capture;
    // The performance overlay: what it measures, and what the game runs on.
    // MangoHud's own layer, when it is running, draws its overlay instead.
    sarusaru::shell::PerformanceStats performance;
    sarusaru::ui::PerformanceInfo performance_info;
    performance_info.gpu = vulkan.properties.deviceName;
    performance_info.api = "Vulkan " + std::to_string(VK_API_VERSION_MAJOR(vulkan.properties.apiVersion)) + "." +
                           std::to_string(VK_API_VERSION_MINOR(vulkan.properties.apiVersion));
#if defined(__APPLE__)
    performance_info.api += " (MoltenVK)";
#endif
    if (mangohud_active) performance_info.api += " + MangoHud";
    performance_info.platform = SDL_GetPlatform();
    performance_info.version = std::string(sarusaru::release_version);
    const auto overlay_level = [&] {
        using sarusaru::shell::PerformanceOverlay;
        return mangohud_active && current.performance_overlay == PerformanceOverlay::MangoHud ? PerformanceOverlay::Off
                                                                                              : current.performance_overlay;
    };
    const auto describe_frame_rate = [&] {
        constexpr float kVblankRate = 60000.0f / 1001.0f;
        const auto rate = std::to_string(current.frame_rate);
        performance_info.target_fps = interpolating ? kVblankRate * static_cast<float>(pictures == 3u ? 2 : 1)
                                    : current.frame_rate == 0u ? kVblankRate : static_cast<float>(current.frame_rate);
        performance_info.frame_rate = current.frame_rate == 0u ? "native frame rate"
                                    : interpolating ? rate + " FPS motion" : rate + " FPS cap";
        performance_info.scale = current.internal_resolution;
    };
    describe_frame_rate();
    std::uint64_t work_start_ns = SDL_GetTicksNS();
    try {
        if (!audio.open(error)) std::cerr << "sarusaru: no sound: " << error << '\n';

        sarusaru::SessionOptions options;
        options.memory_stick = sarusaru::utility::default_memory_stick();
        options.skip_intro_logos = current.skip_intro_logos;
        options.camera_control = true;
        // A game that cannot start (a moved or changed disc image) goes back
        // to the launcher with the reason.
        std::unique_ptr<sarusaru::GameSession> session;
        try {
            session = executable.empty() ? std::make_unique<sarusaru::GameSession>(iso, options)
                                         : std::make_unique<sarusaru::GameSession>(executable, iso, options);
        } catch (const std::exception &failure) {
            start_failure = failure.what();
            throw;
        }
        auto &game = *session;
        // The game text is patched into the game as it starts: a change waits for the next start.
        std::optional<sarusaru::translation::TexturePack> translation_pack;
        if (current.translation_language == "en") {
            translation_pack = sarusaru::translation::TexturePack::load(current.translation_pack,
                sarusaru::disc_id, sarusaru::executable_sha256, [&](std::string_view path) {
                    const auto entry = game.disc.find(path);
                    if (!entry || entry->directory || entry->size > 32u * 1024u * 1024u)
                        throw std::runtime_error("translation pack: missing or oversized source " + std::string(path));
                    return game.disc.read_file(*entry, 32u * 1024u * 1024u);
                });
            translation_pack->apply_strings(game.runtime.memory(), game.elf, sarusaru::load_base);
            translation_pack->apply_dialogue(game.runtime.memory(), game.elf, sarusaru::load_base,
                [&](std::uint32_t size) {
                    const auto uid = game.kernel.allocate_partition_memory("English dialogue", 1u, size, 0u);
                    if (uid < 0) return 0u;
                    return game.kernel.block_head_address(uid);
                });
            std::cout << "Translation: " << translation_pack->locale() << " (" << translation_pack->size()
                      << " menu textures, " << translation_pack->string_count()
                      << " text strings, " << translation_pack->dialogue_count()
                      << " compact messages); untranslated screens retain Japanese\n";
        }
        // The movies' English subtitles: from SARUSARU_SUBTITLES, else the
        // translation pack's own, else the subtitles folder beside the pack
        // or the settings file.
        sarusaru::movie::SubtitleLibrary subtitles;
        const char *subtitle_override = std::getenv("SARUSARU_SUBTITLES");
        const bool overridden = subtitle_override != nullptr && *subtitle_override != '\0';
        if (!overridden && translation_pack && !translation_pack->subtitles().empty()) {
            for (const auto &[key, srt] : translation_pack->subtitles()) {
                try {
                    subtitles.add(key, sarusaru::movie::parse_srt(srt));
                } catch (const std::exception &failure) {
                    std::cerr << "sarusaru: subtitles " << key << " in the translation pack: " << failure.what() << '\n';
                }
            }
            std::cout << "Subtitles: " << subtitles.size() << " movies from the translation pack\n";
        } else {
            std::vector<std::filesystem::path> folders;
            if (overridden) folders.emplace_back(subtitle_override);
            if (!current.translation_pack.empty()) folders.push_back(current.translation_pack.parent_path() / "subtitles");
            folders.push_back(settings_path.parent_path() / "subtitles");
            for (const auto &folder : folders) {
                std::error_code missing;
                if (!std::filesystem::is_directory(folder, missing)) continue;
                subtitles.load_directory(folder, "en");
                std::cout << "Subtitles: " << subtitles.size() << " movies from " << folder.string() << '\n';
                break;
            }
        }
        std::optional<sarusaru::textures::HdTexturePack> hd_textures;
        std::optional<sarusaru::textures::TextureDump> texture_dump;
        // The HD pack, and where textures it lacks are collected. At startup
        // a pack that cannot load stops the game; from the pause menu it
        // leaves the original textures.
        const auto load_textures = [&](const std::filesystem::path &pack) {
            texture_dump.reset();
            hd_textures.reset();
            if (!pack.empty()) {
                hd_textures = sarusaru::textures::HdTexturePack::load(pack, sarusaru::disc_id);
                std::cout << "HD textures: " << hd_textures->size() << " at " << hd_textures->scale() << "x from "
                          << pack.string() << '\n';
            }
            if (!texture_dump_directory.empty()) {
                texture_dump.emplace(texture_dump_directory);
                std::cout << "Dumping textures to " << texture_dump_directory.string() << " (" << texture_dump->known()
                          << " already there)\n";
            } else if (hd_textures) {
                // Textures the pack's recipe could not find on the disc are kept
                // as they are drawn, for the launcher to upscale next time.
                if (auto wanted = hd_textures->wanted()) {
                    const auto count = wanted->size();
                    texture_dump.emplace(hd_textures->directory() / sarusaru::textures::HdTexturePack::kCollectedName,
                                         std::move(wanted));
                    std::cout << "Collecting up to " << count << " textures for the HD pack\n";
                }
            }
        };
        load_textures(current.texture_pack);
        // A renderer for `current`; another replaces it when the resolution or textures change.
        const auto make_renderer = [&] {
            if (renderer) {
                vulkan.wait_idle();
                renderer->destroy();
            }
            renderer = std::make_unique<sarusaru::shell::GeRenderer>(vulkan, current.internal_resolution);
            renderer->set_cel_shading(current.cel_shading);
            if (translation_pack) renderer->set_translation_pack(&*translation_pack);
            if (hd_textures) renderer->set_hd_textures(&*hd_textures);
            if (texture_dump) renderer->set_texture_dump(&*texture_dump);
            renderer->set_pipeline_directory(std::filesystem::absolute(settings_path).parent_path());
            renderer->set_button_prompts(&button_prompts);
            if (!renderer->create(error)) throw psprecomp::Error(error);
        };
        make_renderer();
        auto &memory = game.runtime.memory();
        // Frame interpolation: each draw is also blended with its match in
        // the previous game frame, for the in-between picture. A game frame
        // ends when the game hands the display its next framebuffer.
        sarusaru::gpu::FrameInterpolator interpolator;
        std::array<sarusaru::gpu::DrawCall, sarusaru::gpu::FrameInterpolator::kMaxPictures> between;
        // Where each in-between picture lies between the older frame (0) and the newer (1).
        const auto picture_times = [&]() -> std::span<const float> {
            static constexpr float kOne[] = {0.5f}, kThree[] = {0.25f, 0.5f, 0.75f};
            return pictures == 3u ? std::span<const float>(kThree) : std::span<const float>(kOne);
        };
        std::uint64_t frame_requests = game.display.framebuffer_requests();
        // FOV: the gameplay cameras' own frustum widens (game/camera_fov.hpp),
        // so the game culls for the view it draws. The title, menus and
        // cutscenes keep the native one.
        game.camera_fov.set_degrees(current.fov_degrees);
        // Draw distance: actors measure their fade from a nearer eye (game/draw_distance.hpp).
        game.draw_distance.set_scale(current.draw_distance);
        const auto render_draw = [&](const sarusaru::gpu::DrawCall &call) {
            renderer->draw(memory, call);
            if (!interpolating) return;
            if (const auto requests = game.display.framebuffer_requests(); requests != frame_requests) {
                frame_requests = requests;
                interpolator.end_frame();
            }
            const auto times = picture_times();
            const std::span<sarusaru::gpu::DrawCall> pictured(between.data(), times.size());
            interpolator.interpolate(call, times, pictured);
            renderer->queue_interpolated(memory, pictured);
        };
        game.ge.state().set_draw_sink([&](const sarusaru::gpu::DrawCall &call) {
            if (translation_pack) translation_pack->translate_draw(memory, call, render_draw);
            else render_draw(call);
        });
        std::uint64_t latches = game.display.framebuffer_latches(game.kernel.now_us()), latch_vblank = 0u;
        // 120 FPS motion: the vblank after a new game frame shows the rest of its pictures.
        bool later_half = false;
        game.audio.set_sink([&](std::int32_t channel, std::span<const std::int16_t> samples, bool mono,
                                std::uint32_t left, std::uint32_t right) {
            audio.play(channel, samples, mono, left, right);
        });

        // Applies what the pause menu changed, between two frames.
        const auto apply_settings = [&] {
            const sarusaru::shell::Settings next = game_settings(settings, overrides, settings_path);
            if (next.controls != current.controls) input.emplace(next.controls);
            if (next.fov_degrees != current.fov_degrees) game.camera_fov.set_degrees(next.fov_degrees);
            if (next.draw_distance != current.draw_distance) game.draw_distance.set_scale(next.draw_distance);
            if (next.frame_rate != current.frame_rate) {
                interpolating = sarusaru::shell::interpolates(next);
                pictures = sarusaru::shell::interpolated_pictures(next);
                later_half = false;
                presentation = sarusaru::shell::PresentationClock(interpolating ? 0u : next.frame_rate);
                // The next game frame starts the in-between pictures afresh.
                interpolator.reset();
                frame_requests = game.display.framebuffer_requests();
                latches = game.display.framebuffer_latches(game.kernel.now_us());
                latch_vblank = sarusaru::kernel::vblanks_by(game.kernel.now_us());
            }
            const bool new_textures = next.texture_pack != current.texture_pack;
            const bool new_renderer = new_textures || next.internal_resolution != current.internal_resolution;
            // Kept for the next start: the game text and the intro logos.
            const auto translation_language = current.translation_language;
            const auto translation_pack_path = current.translation_pack;
            const bool skip_intro_logos = current.skip_intro_logos;
            current = next;
            current.translation_language = translation_language;
            current.translation_pack = translation_pack_path;
            current.skip_intro_logos = skip_intro_logos;
            describe_frame_rate();
            if (new_textures) {
                if (renderer) {
                    vulkan.wait_idle();
                    renderer->destroy();
                    renderer.reset();
                }
                try {
                    load_textures(current.texture_pack);
                } catch (const std::exception &failure) {
                    std::cerr << "sarusaru: " << failure.what() << "; the original textures are used\n";
                    load_textures({});
                }
            }
            if (new_renderer) make_renderer();
            else renderer->set_cel_shading(current.cel_shading);
        };

        // SARUSARU_INPUT scripts the pad, as in the bootstrap; the
        // keyboard and gamepads are then ignored.
        const bool scripted = std::getenv("SARUSARU_INPUT") != nullptr && *std::getenv("SARUSARU_INPUT") != '\0';
        if (scripted) {
            auto script = sarusaru::ctrl::parse_input_script(std::getenv("SARUSARU_INPUT"));
            if (!script) throw psprecomp::Error("Malformed SARUSARU_INPUT script");
            game.controller.set_script(std::move(*script));
        }
        // SARUSARU_CAPTURE saves frames for checking the picture unattended.
        const char *capture_directory = std::getenv("SARUSARU_CAPTURE");
        std::uint64_t capture_every_us = 5'000'000u;
        if (const char *every = std::getenv("SARUSARU_CAPTURE_EVERY"); every != nullptr && *every != '\0')
            capture_every_us = static_cast<std::uint64_t>(std::strtod(every, nullptr) * 1e6);
        std::uint64_t next_capture_us = capture_every_us;
        if (const char *from = std::getenv("SARUSARU_CAPTURE_FROM"); from != nullptr && *from != '\0')
            next_capture_us = static_cast<std::uint64_t>(std::strtod(from, nullptr) * 1e6);
        std::uint32_t capture_width = 0u, capture_height = 0u, captures = 0u;
        if (capture_directory != nullptr &&
            !vulkan.create_buffer(4096u * 4096u * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT, capture))
            throw psprecomp::Error("cannot allocate the capture buffer");

        // SARUSARU_TRACE_DRAWS=<seconds> prints the draws of the two vblanks after that game time.
        std::uint64_t trace_at_us = std::numeric_limits<std::uint64_t>::max();
        if (const char *trace = std::getenv("SARUSARU_TRACE_DRAWS"); trace != nullptr && *trace != '\0')
            trace_at_us = static_cast<std::uint64_t>(std::strtod(trace, nullptr) * 1e6);

        // The pause menu, made once for the session.
        sarusaru::ui::Launcher menu(layer, settings, settings_path, sarusaru::supported_disc(),
                                    sarusaru::ui::Launcher::Mode::InGame);
        // The menu opens when its action is pressed, not while it stays held,
        // and the game sees nothing until whatever closed the menu is let go.
        std::uint64_t real_origin_ns = SDL_GetTicksNS();
        std::uint64_t guest_origin_us = game.kernel.now_us();
        bool menu_held = true, settling = false;
        bool save_held = false, load_held = false;
        std::string state_notice;
        std::uint64_t notice_until{};
        // The game's system message boxes, in the same place as the state notices.
        game.messages.shown = [&](const sarusaru::utility::Message &message) {
            using sarusaru::ui::Text;
            constexpr std::uint32_t kNetworkErrors = 0x8041u;  // error facility
            if (!message.text.empty()) state_notice = message.text;
            else if (message.error >> 16u == kNetworkErrors) state_notice = sarusaru::ui::tr(Text::NoMultiplayer);
            else state_notice = sarusaru::ui::format(Text::SystemError, {psprecomp::hex32(message.error)});
            notice_until = SDL_GetTicksNS() + 4'000'000'000ull;
        };
        // Texture packs can change while playing, but game-text patches are
        // fixed at startup and must match the snapshot's executable memory.
        std::string text_identity = current.translation_language;
        if (!current.translation_pack.empty()) {
            std::ifstream pack(current.translation_pack, std::ios::binary);
            std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(pack)), {});
            if (!pack.eof() && pack.fail()) throw psprecomp::Error("Cannot fingerprint the translation pack");
            text_identity += ":" + psprecomp::sha256(bytes);
        }
        const auto queue_state = [&](bool load) {
            game.runtime.set_dispatch_boundary_hook([&, load](psprecomp::Runtime &rt) {
                rt.set_dispatch_boundary_hook({});
                const auto state_path = sarusaru::save_state::slot_path(settings_path, settings.state_slot);
                try {
                    if (translation_pack) translation_pack->flush_draws(render_draw);
                    const std::string configuration = text_identity + ":" + std::to_string(current.internal_resolution);
                    if (!load) {
                        const auto preview = renderer->thumbnail(memory, game.display.framebuffer(1u,game.kernel.now_us()));
                        const auto gpu = renderer->save_state();
                        sarusaru::save_state::NativeState::save(game, state_path, configuration, gpu, preview);
                        state_notice = sarusaru::ui::tr(sarusaru::ui::Text::StateSaved);
                    } else {
                        auto saved = sarusaru::save_state::NativeState::prepare(game, state_path, configuration);
                        renderer->finish_commands();
                        auto replacement = std::make_unique<sarusaru::shell::GeRenderer>(vulkan, current.internal_resolution);
                        replacement->set_cel_shading(current.cel_shading);
                        if (translation_pack) replacement->set_translation_pack(&*translation_pack);
                        if (hd_textures) replacement->set_hd_textures(&*hd_textures);
                        if (texture_dump) replacement->set_texture_dump(&*texture_dump);
                        replacement->set_pipeline_directory(std::filesystem::absolute(settings_path).parent_path());
                        replacement->set_button_prompts(&button_prompts);
                        try {
                            if (!replacement->create(error)) throw psprecomp::Error(error);
                            replacement->begin_frame(vulkan.flush());
                            replacement->load_state(saved.renderer());
                            std::move(saved).apply(game);
                        } catch (...) {
                            vulkan.flush();
                            replacement->destroy();
                            renderer->begin_frame(vulkan.flush());
                            throw;
                        }
                        renderer->destroy(); renderer = std::move(replacement);
                        audio.clear(); interpolator.reset(); between = {}; later_half = false;
                        frame_requests = game.display.framebuffer_requests();
                        latches = game.display.framebuffer_latches(game.kernel.now_us());
                        latch_vblank = sarusaru::kernel::vblanks_by(game.kernel.now_us());
                        presentation = sarusaru::shell::PresentationClock(interpolating ? 0u : current.frame_rate);
                        state_notice = sarusaru::ui::tr(sarusaru::ui::Text::StateLoaded);
                        settling = true;
                    }
                    std::cout << state_notice << ": " << state_path << " at " << game.kernel.now_us() << " us\n";
                } catch (const std::exception &failure) {
                    state_notice = sarusaru::ui::format(sarusaru::ui::Text::StateFailed, {failure.what()});
                    std::cerr << state_notice << '\n';
                }
                notice_until = SDL_GetTicksNS() + 4'000'000'000ull;
                real_origin_ns = SDL_GetTicksNS(); guest_origin_us = game.kernel.now_us();
            });
            game.runtime.request_dispatch_boundary();
            settling = true;
        };

        renderer->begin_frame(vulkan.begin_frame());
        if (load_initial_state) queue_state(true);
        bool quit = false;
        game.kernel.set_frame_observer([&] {
            sarusaru::shell::hitch::enter_observer();
            if (quit) return;
            if (translation_pack) translation_pack->flush_draws(render_draw);
            // A UI script carries on while the game runs (to open the pause menu).
            if (script != nullptr) {
                layer.update_time();
                script->tick(layer);
            }
            SDL_Event event;
            bool system_back = false;
            while (SDL_PollEvent(&event)) {
                if (event.type == SDL_EVENT_QUIT) quit = true;
                // Android's Back button or gesture can press and release in
                // one poll, so remember the event rather than its held state.
                if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
                    event.key.scancode == SDL_SCANCODE_AC_BACK) {
                    system_back = true;
                    continue;
                }
                // Alt+Enter or F11 toggles fullscreen (at the desktop's
                // resolution); the swapchain follows the new size.
                if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
                    (event.key.scancode == SDL_SCANCODE_F11 ||
                     (event.key.scancode == SDL_SCANCODE_RETURN && (event.key.mod & SDL_KMOD_ALT) != 0))) {
                    SDL_SetWindowFullscreen(window, (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) == 0);
                    continue;
                }
                if (event.type == SDL_EVENT_KEY_DOWN) keyboard_used = true;
                else if (event.type == SDL_EVENT_FINGER_DOWN) keyboard_used = false;
                input->handle(event);
                // Dear ImGui's backend reopens its gamepads after these; anything else it would only queue.
                if (event.type == SDL_EVENT_GAMEPAD_ADDED || event.type == SDL_EVENT_GAMEPAD_REMOVED)
                    layer.handle(event);
                else
                    layer.observe(event);
            }
            update_prompts();
            auto controls = input->sample();
            const bool load_requested = controls.load_state && !load_held;
            const bool save_requested = controls.save_state && !save_held;
            load_held = controls.load_state; save_held = controls.save_state;
            if (!settling && !quit && (load_requested || save_requested)) queue_state(load_requested);
            const bool open_menu = (system_back || (controls.menu && !menu_held)) && !quit;
            menu_held = controls.menu;
            // What opened the menu (L3+R3, say) does nothing in the game.
            if (open_menu) controls = {};
            if (settling) {
                settling = controls.pad.buttons != 0u || controls.menu || controls.fast_forward || controls.camera_reset ||
                    controls.save_state || controls.load_state;
                controls = {};
            }
            sarusaru::shell::apply_aiming(controls, sarusaru::game::ability_aiming(memory), current.controls.aim_sensitivity);
            if (!scripted) game.controller.set_pad(controls.pad);
            game.orbit_camera.set_input({controls.camera_x, controls.camera_y, controls.camera_reset});

            std::uint32_t width = 0u, height = 0u;
            const auto framebuffer = game.display.framebuffer(1u, game.kernel.now_us());
            // A newly displayed game frame first shows as the picture
            // between it and the one before, then as itself at the next
            // vblank. Only for frames of two or more vblanks: a game frame
            // of one leaves no vblank to show the in-between picture at.
            // 120 FPS motion shows two pictures a vblank, half a vblank
            // apart: the first and second in-between pictures, then the
            // third and the frame itself.
            std::size_t picture = 0u;
            std::optional<std::size_t> second_picture;
            if (interpolating) {
                renderer->draw_interpolated();
                const auto now = game.kernel.now_us();
                bool in_between = false;
                if (const auto latched = game.display.framebuffer_latches(now); latched != latches) {
                    const auto vblank = sarusaru::kernel::vblanks_by(now);
                    in_between = vblank - latch_vblank >= 2u;
                    latches = latched;
                    latch_vblank = vblank;
                    later_half = false;
                }
                if (pictures == 3u && in_between) {
                    picture = 1u;
                    second_picture = 2u;
                    later_half = true;
                } else if (pictures == 3u && later_half) {
                    picture = 3u;
                    second_picture = 0u;
                    later_half = false;
                } else if (in_between) {
                    picture = 1u;
                }
            }
            // Pictures shown more than once a vblank are each shown at their time.
            const auto pace_presentation = [&](std::uint64_t after_vblank_ns) {
                if (pictures != 3u || controls.fast_forward) return;
                const std::uint64_t target_ns =
                    real_origin_ns + (game.kernel.now_us() - guest_origin_us) * 1000u + after_vblank_ns;
                const std::uint64_t now_ns = SDL_GetTicksNS();
                if (target_ns > now_ns && target_ns - now_ns < kMaxLagNs) {
                    SDL_DelayPrecise(target_ns - now_ns);
                    work_start_ns += target_ns - now_ns;  // waiting is not the vblank's work
                }
            };
            const auto *image = renderer->presentable(memory, framebuffer, width, height, picture);
            const bool capturing = capture.buffer != VK_NULL_HANDLE && image != nullptr &&
                                   game.kernel.now_us() >= next_capture_us;
            if (capturing) {
                capture_width = width;
                capture_height = height;
                vulkan.copy_to_buffer(*image, width, height, capture);
                next_capture_us = game.kernel.now_us() + capture_every_us;
            }
            // A movie's subtitle line is drawn over the picture as it is presented.
            const sarusaru::movie::Cue *cue = nullptr;
            if (current.subtitles && subtitles.size() != 0u)
                if (const auto movie = game.psmf_player.playing()) cue = subtitles.at(movie->path, movie->position_ms);
            const bool due = presentation.due(game.kernel.now_us());
            const bool show_state_notice = !state_notice.empty() && SDL_GetTicksNS() < notice_until;
            const auto *touch = input->touch_controls();
            const auto overlay = overlay_level();
            vulkan.set_gpu_timing(overlay != sarusaru::shell::PerformanceOverlay::Off);
            const auto show = [&](const sarusaru::shell::Image *shown, bool capture_overlay) {
                if (due && shown != nullptr) performance.presented(SDL_GetTicksNS());
                performance_info.render_width = width;
                performance_info.render_height = height;
                if ((cue != nullptr || show_state_notice || touch != nullptr ||
                     overlay != sarusaru::shell::PerformanceOverlay::Off) && due && shown != nullptr) {
                    vulkan.end_frame(shown, width, height, false);
                    if (capture_overlay) {
                        char name[64];
                        std::snprintf(name, sizeof name, "/subtitled_%04u_%08llums.bmp", captures,
                                      static_cast<unsigned long long>(game.kernel.now_us() / 1000u));
                        layer.capture_next(std::string(capture_directory) + name);
                    }
                    layer.present_over(shown, width, height, [&](ImVec2 origin, ImVec2 size) {
                        if (cue) sarusaru::ui::draw_subtitle(cue->text, origin, size);
                        if (show_state_notice) {
                            const auto extent = ImGui::CalcTextSize(state_notice.c_str());
                            const ImVec2 at(origin.x + (size.x - extent.x) * 0.5f, origin.y + 24.0f);
                            auto *draw = ImGui::GetForegroundDrawList();
                            draw->AddRectFilled(ImVec2(at.x-12,at.y-8),ImVec2(at.x+extent.x+12,at.y+extent.y+8),IM_COL32(0,0,0,210),6);
                            draw->AddText(at,IM_COL32(255,255,255,255),state_notice.c_str());
                        }
                        if (touch) sarusaru::ui::draw_touch_controls(touch->state(), touch_pad_type(),
                                                                       ImGui::GetIO().DisplaySize);
                        sarusaru::ui::draw_performance_overlay(overlay, performance, performance_info,
                                                               ImGui::GetIO().DisplaySize);
                    });
                } else {
                    vulkan.end_frame(shown, width, height, due);
                }
            };
            pace_presentation(0u);
            show(image, capturing);
            if (second_picture) {
                renderer->begin_frame(vulkan.begin_frame());
                image = renderer->presentable(memory, framebuffer, width, height, *second_picture);
                pace_presentation(sarusaru::kernel::vblank_time_us(1u) * 500u);
                show(image, false);
            }
            if (open_menu) {
                // The game waits in this callback until the menu closes, over
                // its last picture; nothing it queued plays meanwhile.
                audio.clear();
                game.controller.set_pad({});
                layer.reset_input();
                layer.set_backdrop(image, width, height);
                const auto choice = menu.run(script);
                if (choice == sarusaru::ui::Launcher::Outcome::Quit) quit = true;
                else if (choice == sarusaru::ui::Launcher::Outcome::SaveState) queue_state(false);
                else if (choice == sarusaru::ui::Launcher::Outcome::LoadState) queue_state(true);
                layer.set_backdrop(nullptr, 0u, 0u);
                // The menu had the touches: none it saw lift is still held.
                input->release_touches();
                if (!quit) apply_settings();
                settling = true;
                menu_held = true;
                // Pacing starts again from now rather than catching up.
                real_origin_ns = SDL_GetTicksNS();
                guest_origin_us = game.kernel.now_us();
                sarusaru::shell::hitch::begin_frame();
                performance.resume();
                work_start_ns = SDL_GetTicksNS();
            }
            renderer->begin_frame(vulkan.begin_frame());
            if (game.kernel.now_us() >= trace_at_us) {
                std::fprintf(stderr, "frame at %llu us\n", static_cast<unsigned long long>(game.kernel.now_us()));
                renderer->trace_frames(2u);
                trace_at_us = std::numeric_limits<std::uint64_t>::max();
            }
            if (capturing) {
                // The copy was in the frame just submitted, which may still run.
                vulkan.vkQueueWaitIdle(vulkan.queue);
                char name[64];
                std::snprintf(name, sizeof name, "/frame_%04u_%08llums.bmp", captures++,
                              static_cast<unsigned long long>(game.kernel.now_us() / 1000u));
                SDL_Surface *surface = SDL_CreateSurfaceFrom(static_cast<int>(capture_width),
                    static_cast<int>(capture_height), SDL_PIXELFORMAT_ABGR8888, capture.mapped,
                    static_cast<int>(capture_width * 4u));
                if (surface != nullptr) {
                    SDL_SaveBMP(surface, (std::string(capture_directory) + name).c_str());
                    SDL_DestroySurface(surface);
                }
            }

            sarusaru::shell::hitch::end_frame(game.kernel.now_us());
            {
                const std::uint64_t now_ns = SDL_GetTicksNS(), now_us = game.kernel.now_us();
                performance.vblank_work(now_ns - work_start_ns);
                performance.sample(now_ns, now_us, game.display.framebuffer_latches(now_us), vulkan.gpu_time_ns(),
                                   vulkan.gpu_timing_available());
            }
            // Pace guest time to real time; Tab runs as fast as it can.
            const std::uint64_t guest_ns = (game.kernel.now_us() - guest_origin_us) * 1000u;
            const std::uint64_t target_ns = real_origin_ns + guest_ns;
            const std::uint64_t now_ns = SDL_GetTicksNS();
            const bool fast = controls.fast_forward;
            if (fast || now_ns > target_ns + kMaxLagNs) {
                // Pacing starts again from now. What audio is queued plays on:
                // the game is behind, so there is little of it, and dropping it
                // would turn a slow frame into a gap in the sound (the output
                // already drops a backlog that would add latency).
                real_origin_ns = now_ns;
                guest_origin_us = game.kernel.now_us();
            } else if (target_ns > now_ns) {
                SDL_DelayPrecise(target_ns - now_ns);
            }
            sarusaru::shell::hitch::begin_frame();
            work_start_ns = SDL_GetTicksNS();
            if (quit) game.runtime.stop("Window closed");
        });
        game.run(std::numeric_limits<std::uint64_t>::max());
        if (!quit) {
            std::cerr << "sarusaru: the game stopped: " << game.runtime.stop_reason() << '\n';
            status = 3;
        }
    } catch (const std::exception &failure) {
        std::cerr << "sarusaru: " << failure.what() << '\n';
        status = 1;
    }
    sarusaru::shell::hitch::report();
    vulkan.destroy_buffer(capture);
    if (renderer) renderer->destroy();
    return status;
}

// --install: builds the game module from `iso` with the launcher's builder,
// reporting progress on the terminal.
int install_from_command_line(const std::filesystem::path &iso) {
    using sarusaru::install::Progress;
    using sarusaru::install::ToolchainCheck;
    sarusaru::install::ProcessGroup probe;
    const auto check = sarusaru::install::check_toolchain(probe);
    switch (check.status) {
    case ToolchainCheck::Status::Ready: break;
    case ToolchainCheck::Status::Download:
        std::cout << "Downloading the compiler first (" << check.download_bytes / 1'000'000u << " MB)\n";
        break;
    case ToolchainCheck::Status::NeedXcode:
        std::cerr << "sarusaru: install Xcode's Command Line Tools first (xcode-select --install)\n";
        return 1;
    case ToolchainCheck::Status::NeedCompiler:
        std::cerr << "sarusaru: install a C++ compiler first (g++ or clang++ from your distribution)\n";
        return 1;
    case ToolchainCheck::Status::Unsupported:
        std::cerr << "sarusaru: this build cannot install the game; build it with SARUSARU_GAME_MODULE\n";
        return 1;
    }
    sarusaru::install::GameBuilder builder(iso, sarusaru::supported_disc(), check.download_bytes);
    std::cout << "Installing from " << iso.string() << " with " << builder.jobs() << " compiler jobs\n";
    constexpr const char *kSteps[] = {"Starting", "Preparing the compiler", "Unpacking the compiler", "Reading the disc",
                                      "Generating the code", "Compiling", "Linking", "Done", "Failed", "Cancelled"};
    Progress last;
    last.step = Progress::Step::Done;
    for (;;) {
        const Progress now = builder.progress();
        if (now.step != last.step || (now.step == Progress::Step::Compiling && now.done != last.done)) {
            std::cout << kSteps[static_cast<int>(now.step)];
            if (now.step == Progress::Step::Compiling) std::cout << ' ' << now.done << '/' << now.total;
            std::cout << std::endl;
            last = now;
        }
        if (now.finished()) {
            if (now.step == Progress::Step::Failed) std::cerr << "sarusaru: " << now.error << '\n';
            return now.step == Progress::Step::Done ? 0 : 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
}

} // namespace

int main(int argc, char **argv) {
#if defined(__ANDROID__)
    redirect_output_to_log();
#endif
    GameOverrides overrides;
    std::filesystem::path texture_dump_directory;
    std::filesystem::path settings_path;
    std::vector<std::string_view> paths;
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--version") {
            std::cout << "SaruSaru Recomp " << sarusaru::release_version << '\n';
            return 0;
        }
        if (arg == "--help") {
            std::cout << kUsage;
            return 0;
        }
        if (arg == "--print-default-settings") {
            std::cout << sarusaru::shell::serialize_settings(sarusaru::shell::default_settings());
            return 0;
        }
        if (arg == "--install" && i + 1 < argc) return install_from_command_line(argv[i + 1]);
        if (arg == "--settings" && i + 1 < argc) {
            settings_path = argv[++i];
            continue;
        }
        if (arg == "--translation-pack" && i + 1 < argc) {
            overrides.translation_pack = std::filesystem::absolute(argv[++i]);
            continue;
        }
        if (arg == "--texture-pack" && i + 1 < argc) {
            const std::string_view value = argv[++i];
            overrides.texture_pack = value == "none" ? std::filesystem::path{} : std::filesystem::absolute(value);
            continue;
        }
        if (arg == "--dump-textures" && i + 1 < argc) {
            texture_dump_directory = std::filesystem::absolute(argv[++i]);
            continue;
        }
        if (arg == "--env" && i + 1 < argc) {
            // Before anything reads the environment (SDL_Init included).
            const std::string_view assignment = argv[++i];
            const auto equals = assignment.find('=');
            if (equals == std::string_view::npos || equals == 0u) {
                std::cerr << "sarusaru: --env takes NAME=VALUE\n";
                return 2;
            }
            SDL_setenv_unsafe(std::string(assignment.substr(0, equals)).c_str(),
                              std::string(assignment.substr(equals + 1)).c_str(), 1);
            continue;
        }
        if (arg == "--scale" && i + 1 < argc) {
            const std::string_view value = argv[++i];
            std::uint32_t parsed{};
            const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), parsed);
            if (error != std::errc{} || end != value.data() + value.size() || parsed < 1u || parsed > 8u) {
                std::cerr << "sarusaru: --scale takes 1 to 8\n";
                return 2;
            }
            overrides.scale = parsed;
            continue;
        }
        if (arg.starts_with("--")) {
            std::cerr << "sarusaru: unknown option or missing value: " << arg << '\n';
            return 2;
        }
        paths.push_back(arg);
    }
    if (paths.size() > 2u) {
        std::cerr << kUsage;
        return 2;
    }
    const bool launcher = paths.empty();
    std::filesystem::path executable, iso;
    if (paths.size() == 2u) executable = paths[0];
    if (!paths.empty()) iso = paths.back();

    sarusaru::shell::Settings settings;
    std::optional<std::string> ui_script;
    try {
        if (settings_path.empty()) settings_path = sarusaru::shell::default_settings_path();
        settings = sarusaru::shell::load_settings(settings_path);
        std::cout << "Settings: " << settings_path.string() << '\n';
        ui_script = sarusaru::ui::UiScript::from_environment();
    } catch (const std::exception &error) {
        std::cerr << "sarusaru: " << error.what() << '\n';
        // Started from Finder or Explorer there is no terminal for the error.
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "SaruSaru Recomp", error.what(), nullptr);
        return 2;
    }
#if defined(__ANDROID__)
    SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
#else
    // Trying the on-screen controls on a computer: the mouse touches them.
    if (sarusaru::shell::touch_controls_available()) SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "1");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_GAMEPAD)) {
        std::cerr << "sarusaru: SDL_Init failed: " << SDL_GetError() << '\n';
        return 1;
    }
    int status = 0;
    {
        sarusaru::shell::VulkanContext vulkan;
        std::string error;
        if (!vulkan.vk.load(error)) {
            std::cerr << "sarusaru: " << error << '\n';
            SDL_Quit();
            return 1;
        }
        // MangoHud's layer joins the instance as it is made: chosen at startup only.
        bool mangohud_active = false;
        if (settings.performance_overlay == sarusaru::shell::PerformanceOverlay::MangoHud) {
            mangohud_active = sarusaru::shell::enable_mangohud(vulkan.vk);
            std::cout << (mangohud_active ? "Performance overlay: MangoHud\n"
                                          : "Performance overlay: MangoHud is not available here; the detailed overlay is shown instead\n");
        }
        SDL_Window *window = SDL_CreateWindow("Saru! Get You! SaruSaru Daisakusen", static_cast<int>(settings.window_width),
            static_cast<int>(settings.window_height),
            SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY |
                (settings.fullscreen ? SDL_WINDOW_FULLSCREEN : SDL_WindowFlags{0}));
        try {
            if (window == nullptr) throw psprecomp::Error(std::string("cannot create the window: ") + SDL_GetError());
            set_window_icon(window);
#if defined(__ANDROID__)
            // Started behind the lock screen or another app, the window has
            // no surface to draw on until the app is shown, and it can lose
            // the one it had at any moment: wait for it, and try again if it
            // went while Vulkan was being set up.
            const auto has_surface = [window] {
                return SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER,
                                              nullptr) != nullptr;
            };
            for (;;) {
                while (!has_surface()) {
                    SDL_Event event;
                    if (SDL_WaitEventTimeout(&event, 100) && event.type == SDL_EVENT_QUIT)
                        throw psprecomp::Error("closed before the window was shown");
                }
                if (vulkan.create(window, error)) break;
                if (has_surface()) throw psprecomp::Error(error);
                vulkan.destroy();
            }
#else
            if (!vulkan.create(window, error)) throw psprecomp::Error(error);
#endif
            std::string start_failure;
            // The interface lives for the whole session: the launcher's, then the game's pause menu.
            sarusaru::ui::Layer layer(window, vulkan);
            if (!layer.create(error)) throw psprecomp::Error(error);
            // The script carries on where it left off if the launcher returns.
            std::optional<sarusaru::ui::UiScript> script;
            if (ui_script) script.emplace(*ui_script);
            for (;;) {
                bool load_initial_state = false;
                if (launcher) {
                    sarusaru::ui::Launcher menu(layer, settings, settings_path, sarusaru::supported_disc());
                    if (!start_failure.empty()) menu.show_start_failure(start_failure);
                    const auto choice = menu.run(script ? &*script : nullptr);
                    load_initial_state = choice == sarusaru::ui::Launcher::Outcome::LoadState;
                    if (choice == sarusaru::ui::Launcher::Outcome::Quit) {
                        status = 0;
                        break;
                    }
                    iso = settings.game_disc;
                }
                const auto resolved = game_settings(settings, overrides, settings_path);
                if (resolved.translation_language == "en" && resolved.translation_pack.empty())
                    throw std::runtime_error("English needs a translation pack; use --translation-pack FILE or [translation] pack");
                start_failure.clear();
                status = play(window, vulkan, layer, settings, settings_path, overrides, executable, iso,
                              texture_dump_directory, script ? &*script : nullptr, start_failure, mangohud_active,
                              load_initial_state);
                if (!launcher || start_failure.empty()) break;
            }
        } catch (const std::exception &failure) {
            std::cerr << "sarusaru: " << failure.what() << '\n';
            status = 1;
        }
        vulkan.destroy();
        if (window != nullptr) SDL_DestroyWindow(window);
    }
    SDL_Quit();
    return status;
}
