#include "wayland_adapter.hpp"

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

/*
 * Command-line front end for the generic Wayland layer-shell adapter.
 *
 * Only the documented arguments are accepted.  In particular, the broker path
 * is never discovered by probing: if --socket is omitted and XDG_RUNTIME_DIR is
 * absent, main() reports the missing input instead of guessing a location.
 */

namespace {

volatile sig_atomic_t g_stop_requested = 0;

void request_stop(int) {
    g_stop_requested = 1;
}

void print_usage(const char* program) {
    std::printf(
        "Usage: %s [--socket PATH] [--wayland-display NAME] [--output NAME] "
        "[--pointer-position]\n"
        "\n"
        "  --socket PATH          mirage-display-v1 broker socket path\n"
        "  --wayland-display NAME Wayland display name passed to wl_display_connect\n"
        "  --output NAME          manage only the named wl_output\n"
        "  --pointer-position     forward pointer position from ext-image-copy-capture\n"
        "  --help                 show this message and exit\n"
        "\n"
        "Without --socket the adapter uses "
        "$XDG_RUNTIME_DIR/mirage-wallpaper/display-v1.sock.\n",
        program);
}

bool take_value(const int argc, char** argv, int* index, const char* option,
                std::string* destination) {
    if (*index + 1 >= argc) {
        std::fprintf(stderr, "%s requires a value\n", option);
        return false;
    }
    ++(*index);
    *destination = argv[*index];
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    WaylandAdapterOptions options;

    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--help") {
            print_usage(argv[0]);
            return 0;
        }
        if (argument == "--pointer-position") {
            options.pointer_position = true;
            continue;
        }
        if (argument == "--socket") {
            if (!take_value(argc, argv, &index, "--socket", &options.socket_path)) {
                return 2;
            }
            continue;
        }
        if (argument == "--wayland-display") {
            if (!take_value(argc, argv, &index, "--wayland-display",
                            &options.wayland_display)) {
                return 2;
            }
            continue;
        }
        if (argument == "--output") {
            if (!take_value(argc, argv, &index, "--output", &options.output_name)) {
                return 2;
            }
            continue;
        }
        std::fprintf(stderr, "unknown argument: %s\n", argument.c_str());
        print_usage(argv[0]);
        return 2;
    }

    if (options.socket_path.empty()) {
        const char* const runtime_directory = std::getenv("XDG_RUNTIME_DIR");
        if (runtime_directory == nullptr || runtime_directory[0] == '\0') {
            std::fprintf(stderr,
                         "XDG_RUNTIME_DIR is not set and --socket was not provided\n");
            return 2;
        }
        options.socket_path = std::string(runtime_directory) +
                              "/mirage-wallpaper/display-v1.sock";
    }

    struct sigaction action {};
    action.sa_handler = request_stop;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;
    if (sigaction(SIGINT, &action, nullptr) != 0 ||
        sigaction(SIGTERM, &action, nullptr) != 0) {
        std::fprintf(stderr, "cannot install signal handlers: %s\n",
                     std::strerror(errno));
        return 1;
    }

    return run_wayland_adapter(options, g_stop_requested);
}
