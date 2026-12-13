#include <dlfcn.h>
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

#include "starboard/event.h"

std::string g_content_dir = "/work/evergreen/unpacked/content";
std::string g_cache_dir = "/tmp/cobalt-cache";
std::string g_storage_dir = "/tmp/cobalt-storage";
uint32_t g_win_width = 1920;
uint32_t g_win_height = 1080;
std::atomic<bool> g_stop_requested{false};
std::atomic<uint64_t> g_swap_count{0};
std::mutex g_frame_mutex;
std::vector<uint8_t> g_last_frame_rgba;
void (*g_cobalt_event_handle)(const SbEvent*) = nullptr;

extern void matte_pump_events_for_ms(int duration_ms);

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

    mkdir(g_cache_dir.c_str(), 0755);
    mkdir(g_storage_dir.c_str(), 0755);

    std::fprintf(stderr, "[matte-cobalt] dlopen(%s)...\n", lib_path);
    void* handle = dlopen(lib_path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        std::fprintf(stderr, "[matte-cobalt] dlopen failed: %s\n", dlerror());
        return 1;
    }

    auto get_sabi = reinterpret_cast<const char* (*)()>(dlsym(handle, "GetEvergreenSabiString"));
    g_cobalt_event_handle = reinterpret_cast<void (*)(const SbEvent*)>(dlsym(handle, "SbEventHandle"));
    if (!g_cobalt_event_handle) {
        std::fprintf(stderr, "[matte-cobalt] SbEventHandle not found\n");
        return 1;
    }
    std::fprintf(stderr, "[matte-cobalt] loaded! SABI=%s\n", get_sabi ? get_sabi() : "(null)");

    std::string url_arg = std::string("--url=") + url;
    const char* cobalt_argv[] = {"cobalt", url_arg.c_str(), nullptr};
    SbEventStartData start_data{};
    start_data.argument_count = 2;
    start_data.argument_values = const_cast<char**>(cobalt_argv);
    start_data.link = nullptr;

    SbEvent start_ev{};
    start_ev.type = kSbEventTypeStart;
    start_ev.timestamp = 0;
    start_ev.data = &start_data;

    std::fprintf(stderr, "[matte-cobalt] starting Cobalt with %s (%ux%u)...\n", url, g_win_width, g_win_height);
    g_cobalt_event_handle(&start_ev);

    matte_pump_events_for_ms(run_ms);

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
    return 0;
}
