#ifndef AURORA_MEASUREMENT_CONTROLLER_HPP
#define AURORA_MEASUREMENT_CONTROLLER_HPP

#include "server.h"

#include <array>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <vector>

struct ControllerConfig {
    server_config_t protocol_config;
    std::string interface;
};

class Controller {
public:
    explicit Controller(ControllerConfig config);
    Controller(const Controller&) = delete;
    Controller& operator=(const Controller&) = delete;
    Controller(Controller&&) = delete;
    Controller& operator=(Controller&&) = delete;

    void work_loop();

private:
    void resolve_interface();
    void init_socket();
    void init_protocol();
    void handle_rx();
    void handle_timers();
    int get_poll_timeout() const;
    void dispatch(const server_event_t& event);
    void check_protocol_status(server_status_t status, const char* operation) const;
    void print_results() const;
    void shutdown() noexcept;
    void remember_callback_error() noexcept;

    static bool send_unicast(void*, server_endpoint_t, const uint8_t*, size_t) noexcept;
    static bool send_broadcast(void*, uint16_t, const uint8_t*, size_t) noexcept;
    static uint64_t monotonic_now_ns(void*) noexcept;
    static bool timer_arm(void*, server_timer_t, uint64_t) noexcept;
    static void timer_cancel(void*, server_timer_t) noexcept;

    static void experiment_finished(void*, const server_sta_t*, size_t) noexcept;

    const ControllerConfig config;
    uint32_t interface_ipv4 = 0;   /* Host order. */
    uint32_t broadcast_ipv4 = 0;   /* Host order (directed broadcast of the iface). */
    int socket_fd = -1;
    server_t server{};
    std::vector<server_sta_t> stations;
    std::array<std::optional<std::uint64_t>, 3> timers{};
    std::exception_ptr callback_error;
    bool finished = false;
    bool used = false;
};

#endif
