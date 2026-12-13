#ifndef AURORA_LINUX_CLIENT_ADAPTER_HPP
#define AURORA_LINUX_CLIENT_ADAPTER_HPP

#include "client.h"

#include <array>
#include <cstdint>
#include <exception>
#include <optional>

struct ClientAdapterConfig {
    std::uint32_t server_ipv4; // Host order.
    std::uint32_t bind_ipv4 = 0;
    std::uint8_t sta_tag = 0;
};

class ClientAdapter {
public:
    explicit ClientAdapter(ClientAdapterConfig config);
    ~ClientAdapter();
    ClientAdapter(const ClientAdapter&) = delete;
    ClientAdapter& operator=(const ClientAdapter&) = delete;

    void work_loop();

private:
    void open_socket();
    void close_socket() noexcept;
    void check_status(client_status_t status, const char* operation) const;
    void remember_error() noexcept;
    void defer(client_event_t event);
    void dispatch(const client_event_t& event);
    void handle_local_events();
    void handle_timers();
    void handle_rx();
    int get_poll_timeout() const;
    void generate_due_packet();
    bool send_datagram(client_endpoint_t destination, const uint8_t* bytes, size_t size) const noexcept;

    static bool network_init(void*) noexcept;
    static bool send_control(void*, client_endpoint_t, const uint8_t*, size_t) noexcept;
    static bool ptp_start(void*) noexcept;
    static uint64_t monotonic_now_ns(void*) noexcept;
    static bool synchronized_now_ns(void*, int64_t*) noexcept;
    static bool timer_arm(void*, client_timer_t, uint64_t) noexcept;
    static void timer_cancel(void*, client_timer_t) noexcept;
    static client_configure_result_t generator_configure(void*, const protocol_start_test_t*) noexcept;
    static bool generator_start(void*, const protocol_start_test_t*, uint64_t) noexcept;
    static bool generator_stop(void*) noexcept;
    static bool reset_services(void*) noexcept;

    const ClientAdapterConfig config;
    int socket_fd = -1;
    client_t client{};
    std::array<std::optional<std::uint64_t>, 3> timers{};
    std::optional<client_event_t> local_event;
    std::exception_ptr callback_error;
    bool completed = false;
    bool ptp_ready = false;

    std::optional<protocol_start_test_t> generator_config;
    protocol_test_done_t counters{};
    std::uint64_t start_deadline = 0;
    std::uint64_t end_deadline = 0;
    std::optional<std::uint64_t> next_packet;
    std::array<std::uint8_t, PROTOCOL_MAX_UDP_PAYLOAD> tx_buffer;
    std::array<std::uint8_t, PROTOCOL_MAX_UDP_PAYLOAD> rx_buffer;
};

#endif
