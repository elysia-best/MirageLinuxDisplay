#ifndef MIRAGE_WAYLAND_ADAPTER_HPP
#define MIRAGE_WAYLAND_ADAPTER_HPP

#include <csignal>
#include <cstdint>
#include <string>

/*
 * Command-line-facing configuration for the generic Wayland layer-shell
 * adapter.  The strings are copied by the adapter before it touches Wayland or
 * the broker; no value is read from the environment except the documented
 * XDG_RUNTIME_DIR default resolved in main().
 */
struct WaylandAdapterOptions {
    std::string socket_path;
    std::string wayland_display;
    std::string output_name;
    bool pointer_position = false;
};

/*
 * Runs the adapter until SIGINT/SIGTERM is observed.  Returns 0 after a clean
 * signal-driven shutdown and a non-zero status when the command line or the
 * compositor lacks a required protocol.  Lost Wayland or broker connections
 * are retried internally, so they do not terminate the process.  The stop flag
 * is borrowed from main() and is read only from this single event loop.
 */
int run_wayland_adapter(const WaylandAdapterOptions& options,
                        const volatile sig_atomic_t& stop_requested);

#endif
