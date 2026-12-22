// Kairo98 port: headless smoke front end for the PC-98 machine core.
//
// Usage:
//   kairo98-cli <work-dir> [--frames N] [--hdd img.hdi] [--floppy-a img] [--floppy-b img]
//               [--cd img] [--shot out.ppm] [--audio out.raw] [--stop-at-prompt]
//               [--key FRAME:CODE:DOWN]   (repeatable; inject a PC-98 scancode for the smoke test)
//
// Without --hdd/--floppy-a a blank 20 MB SASI hard disk is created in <work-dir> and booted
// from the built-in HLE BIOS, which should reach the DOS prompt. This tool is the first step
// of the BananaOS port: it only proves the core compiles and runs on the host (and later on
// the handheld) and prints what the guest shows.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include "kairo/machine_core.h"

namespace fs = std::filesystem;

#ifndef KAIRO98_FONT_PATH
#define KAIRO98_FONT_PATH "assets/kairo98-font.bmp"
#endif

static bool write_ppm(const std::string &path, uint32_t w, uint32_t h, const uint8_t *rgba)
{
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (uint64_t i = 0; i < (uint64_t)w * h; ++i) {
        const uint8_t rgb[3] = {rgba[i * 4 + 0], rgba[i * 4 + 1], rgba[i * 4 + 2]};
        std::fwrite(rgb, 1, 3, f);
    }
    std::fclose(f);
    return true;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::fprintf(stderr,
            "usage: %s <work-dir> [--frames N] [--hdd img] [--floppy-a img] [--floppy-b img]\n"
            "       [--cd img] [--shot out.ppm] [--audio out.raw] [--stop-at-prompt]\n",
            argv[0]);
        return 2;
    }

    const fs::path work = fs::absolute(fs::path(argv[1]));
    std::error_code ec;
    fs::create_directories(work, ec);

    uint64_t max_frames = 400;
    std::string hdd, fa, fb, cd, shot, audio_out;
    bool stop_at_prompt = false;
    int cpu_multiple = 1;
    struct ScriptedKey { unsigned long long frame; unsigned code; bool down; };
    std::vector<ScriptedKey> scripted_keys;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](const char *name) -> std::string {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", name); std::exit(2); }
            return argv[++i];
        };
        if (a == "--frames") max_frames = std::strtoull(need("--frames").c_str(), nullptr, 10);
        else if (a == "--hdd") hdd = need("--hdd");
        else if (a == "--floppy-a") fa = need("--floppy-a");
        else if (a == "--floppy-b") fb = need("--floppy-b");
        else if (a == "--cd") cd = need("--cd");
        else if (a == "--shot") shot = need("--shot");
        else if (a == "--audio") audio_out = need("--audio");
        else if (a == "--stop-at-prompt") stop_at_prompt = true;
        else if (a == "--cpu-multiple") cpu_multiple = std::atoi(need("--cpu-multiple").c_str());
        else if (a == "--key") {
            const std::string s = need("--key");
            unsigned long long f = 0;
            unsigned code = 0, down = 1;
            if (std::sscanf(s.c_str(), "%llu:%x:%u", &f, &code, &down) < 2) {
                std::fprintf(stderr, "--key wants FRAME:CODE[:DOWN]\n");
                return 2;
            }
            scripted_keys.push_back({f, code, down != 0});
        }
        else { std::fprintf(stderr, "unknown option: %s\n", a.c_str()); return 2; }
    }

    // Boot media. A hard disk wins over floppy A (the core boots from its first ready disk).
    if (hdd.empty() && fa.empty()) {
        hdd = (work / "blank-sasi20.hdi").string();
        if (!fs::exists(hdd)) {
            std::string err = kairo::create_blank_disk("sasi-20", hdd);
            if (!err.empty()) {
                std::fprintf(stderr, "create_blank_disk: %s\n", err.c_str());
                return 1;
            }
        }
    }

    kairo::Launch launch;
    launch.firmware = (work / "firmware").string();
    launch.home = (work / "home").string();
    fs::create_directories(launch.firmware, ec);
    fs::create_directories(launch.home, ec);
    launch.media = {fa, fb, cd, hdd};
    launch.settings = {
        {"font", KAIRO98_FONT_PATH},
        {"baseClock", "20"},
        {"gdcClock", "25"},
        {"cpuMultiple", std::to_string(cpu_multiple)},
        {"skipMemoryCheck", "off"},
        {"ownBios", "off"},
        {"midiOut", "none"},
    };

    std::string error;
    std::unique_ptr<kairo::MachineCore> core = kairo::create_core(launch, error);
    if (!core) {
        std::fprintf(stderr, "create_core failed: %s\n", error.c_str());
        return 1;
    }

    FILE *audio_file = nullptr;
    if (!audio_out.empty()) {
        audio_file = std::fopen(audio_out.c_str(), "wb");
        if (!audio_file) { std::fprintf(stderr, "cannot write %s\n", audio_out.c_str()); return 1; }
    }

    std::vector<int16_t> audio(8192 * 2);
    uint64_t audio_frames = 0, heard = 0, frames = 0;
    bool prompt_seen = false;
    uint32_t width = 0, height = 0;
    const uint8_t *last_pixels = nullptr;

    while (frames < max_frames) {
        for (const ScriptedKey &k : scripted_keys)
            if (k.frame == frames) core->key(k.code, k.down);
        if (!core->run_frame()) {
            std::fprintf(stderr, "run_frame failed at frame %llu: %s\n",
                         (unsigned long long)frames, core->error().c_str());
            break;
        }
        ++frames;

        // Drain the frame's sound.
        for (;;) {
            const uint32_t n = core->read_audio(audio.data(), 8192);
            if (n == 0) break;
            audio_frames += n;
            bool any = false;
            for (uint32_t i = 0; i < n * 2; ++i) if (audio[i] != 0) { any = true; break; }
            if (any) ++heard;
            if (audio_file) std::fwrite(audio.data(), sizeof(int16_t) * 2, n, audio_file);
        }

        const std::string details = core->details();
        if (details.find("prompt=1") != std::string::npos && !prompt_seen) {
            prompt_seen = true;
            std::printf("frame %llu: %s\n", (unsigned long long)frames, details.c_str());
            if (stop_at_prompt) break;
        }
        if (frames % 60 == 0) {
            std::printf("frame %llu: %s\n", (unsigned long long)frames, details.c_str());
            std::fflush(stdout);
        }
    }
    if (audio_file) std::fclose(audio_file);

    last_pixels = core->frame(width, height);
    std::printf("frames=%llu width=%u height=%u signature=%016llx audio_frames=%llu heard_frames=%llu details=%s\n",
                (unsigned long long)frames, width, height,
                (unsigned long long)core->screen_signature(),
                (unsigned long long)audio_frames, (unsigned long long)heard,
                core->details().c_str());
    if (!shot.empty() && last_pixels && width && height) {
        if (write_ppm(shot, width, height, last_pixels))
            std::printf("wrote %s\n", shot.c_str());
        else
            std::fprintf(stderr, "cannot write %s\n", shot.c_str());
    }

    const std::string close_error = core->close();
    if (!close_error.empty()) std::fprintf(stderr, "close: %s\n", close_error.c_str());
    return core->error().empty() ? 0 : 1;
}
