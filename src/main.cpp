// Standalone software-rendered screenshot diagnostic. The packaged app
// uses the Rust host and receives real compositor events.
#include <algorithm>
#include <chrono>
#include <thread>
#include <execinfo.h>
#include <signal.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>
#include <atomic>
#include <sys/stat.h>

#include "matte_cobalt_bridge.h"

static uint32_t g_win_width = 1920;
static uint32_t g_win_height = 1080;
static std::atomic<uint64_t> g_swap_count{0};
static std::mutex g_frame_mutex;
static std::vector<uint8_t> g_last_frame_rgba;

static void receive_frame(void*, const uint8_t* pixels, uint32_t w, uint32_t h) {
    std::lock_guard<std::mutex> lk(g_frame_mutex);
    g_win_width = w;
    g_win_height = h;
    const size_t stride = w * 4;
    g_last_frame_rgba.resize(stride * h);
    for (uint32_t i = 0; i < h; ++i)
        std::memcpy(g_last_frame_rgba.data() + i * stride, pixels + (h - 1 - i) * stride, stride);
    ++g_swap_count;
}

static void save_ppm(const char* path, uint32_t w, uint32_t h, const std::vector<uint8_t>& rgba) {
    FILE* f = std::fopen(path, "wb");
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", w, h);
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        std::fputc(rgba[i + 0], f);
        std::fputc(rgba[i + 1], f);
        std::fputc(rgba[i + 2], f);
    }
    std::fclose(f);
}

static void print_self_mem() {
    std::ifstream status("/proc/self/status");
    std::ifstream smaps("/proc/self/smaps_rollup");
    std::string line;
    long rss = 0, pss = 0;
    while (std::getline(status, line)) {
        if (line.rfind("VmRSS:", 0) == 0) std::sscanf(line.c_str(), "VmRSS: %ld", &rss);
    }
    while (std::getline(smaps, line)) {
        if (line.rfind("Pss:", 0) == 0) std::sscanf(line.c_str(), "Pss: %ld", &pss);
    }
    std::fprintf(stderr, "[matte-cobalt] SINGLE PROCESS: RSS %.1f MiB | TRUE PSS %.1f MiB | swaps=%llu\n",
                 rss / 1024.0, pss / 1024.0, (unsigned long long)g_swap_count.load());
}

static void segv_handler(int sig) {
    void* bt[32];
    int n = backtrace(bt, 32);
    std::fprintf(stderr, "\n[matte-cobalt] CRASH sig=%d:\n", sig);
    backtrace_symbols_fd(bt, n, STDERR_FILENO);
    _exit(128 + sig);
}

int main(int argc, char** argv) {
    signal(SIGSEGV, segv_handler);
    signal(SIGABRT, segv_handler);
    const char* lib_path = "/work/evergreen/unpacked/lib/libcobalt.so";
    const char* url = "https://www.youtube.com/tv";
    int run_ms = 12000;

    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--url") == 0 && i + 1 < argc) url = argv[++i];
        else if (std::strcmp(argv[i], "--ms") == 0 && i + 1 < argc) run_ms = std::atoi(argv[++i]);
    }

    CobaltConfig config{};
    config.lib_path = lib_path;
    config.content_dir = "/app/cobalt/content";
    config.font_dir = "/app/cobalt/fonts/font_files";
    config.font_cfg_dir = "/app/cobalt/fonts/config";
    config.cache_dir = "/tmp/cobalt-cache";
    config.storage_dir = "/tmp/cobalt-storage";
    config.url = url;
    config.width = g_win_width;
    config.height = g_win_height;
    config.video_pixel_ratio = 1;
    config.on_frame = receive_frame;
    if (!matte_cobalt_start(&config)) return 1;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(run_ms);
    while (!matte_cobalt_stop_requested() && std::chrono::steady_clock::now() < end) {
        auto delay = std::min<uint64_t>(matte_cobalt_dispatch(), 4000);
        std::this_thread::sleep_for(std::chrono::microseconds(delay));
    }
    matte_cobalt_stop();
    print_self_mem();

    {
        std::lock_guard<std::mutex> lk(g_frame_mutex);
        if (!g_last_frame_rgba.empty()) {
            mkdir("/work/shots", 0755);
            save_ppm("/work/shots/cobalt-yt.ppm", g_win_width, g_win_height, g_last_frame_rgba);
            std::fprintf(stderr, "[matte-cobalt] wrote /work/shots/cobalt-yt.ppm\n");
        } else {
            std::fprintf(stderr, "[matte-cobalt] no frame swapped yet\n");
        }
    }
    return g_swap_count.load() ? 0 : 1;
}
