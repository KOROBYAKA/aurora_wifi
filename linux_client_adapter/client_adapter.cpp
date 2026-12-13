#include "client_adapter.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <poll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>

namespace {

constexpr std::int64_t ns_per_second = 1000000000;
constexpr std::uint64_t ns_per_ms = 1000000;
constexpr std::array timer_events{CLIENT_EVENT_RETRY_TIMEOUT, CLIENT_EVENT_START_TIME_REACHED,
                                  CLIENT_EVENT_TEST_TIMEOUT};

[[noreturn]] void fail_system(const char* operation, int error)
{
    throw std::system_error(error, std::generic_category(), operation);
}

class StopSignals {
public:
    StopSignals()
    {
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTERM);
        if (::sigprocmask(SIG_BLOCK, &mask, &previous) == -1) {
            fail_system("block termination signals", errno);
        }
        fd = ::signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC);
        if (fd == -1) {
            const int error = errno;
            ::sigprocmask(SIG_SETMASK, &previous, nullptr);
            fail_system("signalfd", error);
        }
    }

    ~StopSignals()
    {
        ::close(fd);
        ::sigprocmask(SIG_SETMASK, &previous, nullptr);
    }

    StopSignals(const StopSignals&) = delete;
    StopSignals& operator=(const StopSignals&) = delete;

    int fd;

private:
    sigset_t previous{};
};

timespec read_clock(clockid_t clock, const char* operation)
{
    timespec stamp{};
    if (::clock_gettime(clock, &stamp) == -1) {
        fail_system(operation, errno);
    }
    if (stamp.tv_nsec < 0 || stamp.tv_nsec >= ns_per_second) {
        throw std::runtime_error(std::string(operation) + ": invalid nanosecond fraction");
    }
    return stamp;
}

std::uint64_t read_monotonic_ns()
{
    const auto stamp = read_clock(CLOCK_MONOTONIC, "clock_gettime(CLOCK_MONOTONIC)");
    const auto fraction = static_cast<std::uint64_t>(stamp.tv_nsec);
    const auto seconds = static_cast<std::uint64_t>(stamp.tv_sec);
    if (stamp.tv_sec < 0 || seconds > (UINT64_MAX - fraction) / ns_per_second) {
        throw std::overflow_error("Invalid monotonic timestamp");
    }
    return seconds * ns_per_second + fraction;
}

std::int64_t read_realtime_ns()
{
    const auto stamp = read_clock(CLOCK_REALTIME, "clock_gettime(CLOCK_REALTIME)");
    const auto sec = static_cast<std::int64_t>(stamp.tv_sec);
    const auto fraction = static_cast<std::int64_t>(stamp.tv_nsec);
    if (sec >= 0 && sec <= (INT64_MAX - fraction) / ns_per_second) {
        return sec * ns_per_second + fraction;
    }
    if (sec < 0 && sec + 1 >= INT64_MIN / ns_per_second) {
        // Shift a second into the fraction to keep the intermediate product representable.
        const auto whole = (sec + 1) * ns_per_second;
        const auto rest = fraction - ns_per_second;
        if (whole >= INT64_MIN - rest) {
            return whole + rest;
        }
    }
    throw std::overflow_error("Realtime timestamp does not fit in int64_t nanoseconds");
}

std::string interface_for(std::uint32_t ipv4)
{
    ifaddrs* head = nullptr;
    if (::getifaddrs(&head) == -1) {
        fail_system("getifaddrs for --bind-ip", errno);
    }
    const std::unique_ptr<ifaddrs, decltype(&::freeifaddrs)> addresses(head, ::freeifaddrs);
    std::string name;
    for (auto* entry = head; entry; entry = entry->ifa_next) {
        if (entry->ifa_addr && entry->ifa_addr->sa_family == AF_INET &&
            ntohl(reinterpret_cast<const sockaddr_in*>(entry->ifa_addr)->sin_addr.s_addr) == ipv4) {
            if (!name.empty()) {
                throw std::invalid_argument("--bind-ip matches more than one interface address");
            }
            name = entry->ifa_name;
        }
    }
    if (name.empty()) {
        throw std::invalid_argument("--bind-ip is not assigned to a local interface");
    }
    for (auto* entry = head; entry; entry = entry->ifa_next) {
        if (name == entry->ifa_name && entry->ifa_addr && entry->ifa_addr->sa_family == AF_INET &&
            ntohl(reinterpret_cast<const sockaddr_in*>(entry->ifa_addr)->sin_addr.s_addr) != ipv4) {
            throw std::invalid_argument("--bind-ip requires an interface with just one IPv4 address");
        }
    }
    return name;
}

int poll_timeout(std::optional<std::uint64_t> deadline)
{
    if (!deadline) {
        return -1;
    }
    const auto now = read_monotonic_ns();
    if (*deadline <= now) {
        return 0;
    }
    const auto remaining = *deadline - now;
    const auto ms = remaining / ns_per_ms + (remaining % ns_per_ms != 0);
    constexpr auto max_timeout = std::numeric_limits<int>::max();
    return ms > static_cast<std::uint64_t>(max_timeout) ? max_timeout : static_cast<int>(ms);
}

} // namespace

ClientAdapter::ClientAdapter(ClientAdapterConfig settings) : config(settings) {}

ClientAdapter::~ClientAdapter()
{
    close_socket();
}

void ClientAdapter::open_socket()
{
    socket_fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (socket_fd < 0) {
        fail_system("create STA UDP socket", errno);
    }
    if (config.bind_ipv4 != INADDR_ANY) {
        const auto interface = interface_for(config.bind_ipv4);
        if (::setsockopt(socket_fd, SOL_SOCKET, SO_BINDTODEVICE, interface.c_str(),
                         static_cast<socklen_t>(interface.size() + 1)) == -1) {
            fail_system("setsockopt(SO_BINDTODEVICE)", errno);
        }
    }
    // Binding to a unicast address would miss REINIT packets sent to a broadcast address.
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(PROTOCOL_STA_PORT);
    if (::bind(socket_fd, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == -1) {
        fail_system("bind STA UDP socket", errno);
    }
}

void ClientAdapter::close_socket() noexcept
{
    if (socket_fd >= 0) {
        ::close(socket_fd);
        socket_fd = -1;
    }
}

void ClientAdapter::work_loop()
{
    StopSignals stop;
    open_socket();
    std::fprintf(stderr, "Linux STA listening on UDP %u (tag %u)\n",
                 static_cast<unsigned>(PROTOCOL_STA_PORT), static_cast<unsigned>(config.sta_tag));

    client_ops_t ops{};
    ops.context = this;
    ops.network_init = network_init;
    ops.send_control = send_control;
    ops.ptp_start = ptp_start;
    ops.monotonic_now_ns = monotonic_now_ns;
    ops.synchronized_now_ns = synchronized_now_ns;
    ops.timer_arm = timer_arm;
    ops.timer_cancel = timer_cancel;
    ops.generator_configure = generator_configure;
    ops.generator_start = generator_start;
    ops.generator_stop = generator_stop;
    ops.reset_services = reset_services;
    check_status(client_init(&client, &ops, config.server_ipv4), "client_init");

    while (!completed) {
        handle_timers();
        handle_local_events();
        generate_due_packet();

        pollfd ready[] = {{socket_fd, POLLIN, 0}, {stop.fd, POLLIN, 0}};
        if (::poll(ready, 2, get_poll_timeout()) == -1) {
            if (errno == EINTR) {
                continue;
            }
            fail_system("poll STA UDP socket", errno);
        }
        if (ready[1].revents & POLLIN) {
            signalfd_siginfo signal{};
            while (::read(stop.fd, &signal, sizeof(signal)) == sizeof(signal)) {}
            std::fputs("Linux STA interrupted\n", stderr);
            break;
        }
        if ((ready[0].revents | ready[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
            throw std::runtime_error("poll reported a STA socket or signal descriptor error");
        }
        // Only one datagram per iteration, even if the socket remains readable.
        if (ready[0].revents & POLLIN) {
            handle_rx();
        }
    }
    close_socket();
}

void ClientAdapter::check_status(client_status_t status, const char* operation) const
{
    if (callback_error) {
        std::rethrow_exception(callback_error);
    }
    if (status != CLIENT_OK) {
        throw std::runtime_error(std::string(operation) + ": protocol client failed");
    }
}

void ClientAdapter::remember_error() noexcept
{
    if (!callback_error) {
        callback_error = std::current_exception();
    }
}

void ClientAdapter::defer(client_event_t event)
{
    if (local_event) {
        throw std::logic_error("Overlapping local client completions");
    }
    local_event = event;
}

void ClientAdapter::dispatch(const client_event_t& event)
{
    const auto previous = client_get_protocol_state(&client);
    check_status(client_handle_event(&client, &event), "client_handle_event");
    // Only the final report's matching ACK returns FINISHED to READY.
    if (previous == CLIENT_PROTOCOL_FINISHED && client_get_protocol_state(&client) == CLIENT_PROTOCOL_READY) {
        completed = true;
        std::fputs("Experiment complete (TEST_DONE acknowledged)\n", stderr);
    }
}

void ClientAdapter::handle_local_events()
{
    while (local_event && !completed) {
        const auto event = *local_event;
        local_event.reset();
        dispatch(event);
    }
}

void ClientAdapter::handle_timers()
{
    while (!completed) {
        const auto now = read_monotonic_ns();
        std::optional<size_t> due;
        for (size_t i = 0; i < timers.size(); ++i) {
            if (timers[i] && *timers[i] <= now && (!due || *timers[i] < *timers[*due])) {
                due = i;
            }
        }
        if (!due) {
            return;
        }
        timers[*due].reset();
        client_event_t event{};
        event.type = timer_events[*due];
        dispatch(event);
    }
}

void ClientAdapter::handle_rx()
{
    sockaddr_in source{};
    iovec data{rx_buffer.data(), rx_buffer.size()};
    msghdr message{};
    message.msg_name = &source;
    message.msg_namelen = sizeof(source);
    message.msg_iov = &data;
    message.msg_iovlen = 1;

    const auto received = ::recvmsg(socket_fd, &message, 0);
    if (received == -1) {
        const int error = errno;
        if (error == EINTR || error == EAGAIN || error == EWOULDBLOCK) {
            return;
        }
        fail_system("recvmsg STA UDP socket", error);
    }
    if ((message.msg_flags & MSG_TRUNC) || message.msg_namelen < sizeof(source) ||
        source.sin_family != AF_INET) {
        return;
    }

    client_event_t event{};
    event.type = CLIENT_EVENT_RX_MESSAGE;
    event.data.rx.source = {ntohl(source.sin_addr.s_addr), ntohs(source.sin_port)};
    if (protocol_decode(rx_buffer.data(), static_cast<size_t>(received), &event.data.rx.message)) {
        dispatch(event); // The Protocol Client validates the server endpoint and message direction.
    }
}

int ClientAdapter::get_poll_timeout() const
{
    if (local_event) {
        return 0;
    }
    auto earliest = next_packet;
    for (const auto& timer : timers) {
        if (timer && (!earliest || *timer < *earliest)) {
            earliest = timer;
        }
    }
    return poll_timeout(earliest);
}

bool ClientAdapter::send_datagram(client_endpoint_t destination, const uint8_t* bytes,
                                  size_t size) const noexcept
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(destination.ipv4);
    address.sin_port = htons(destination.port);
    ssize_t sent;
    do {
        sent = ::sendto(socket_fd, bytes, size, 0, reinterpret_cast<const sockaddr*>(&address),
                        sizeof(address));
    } while (sent == -1 && errno == EINTR);
    return sent >= 0 && static_cast<size_t>(sent) == size;
}

void ClientAdapter::generate_due_packet()
{
    if (!next_packet) {
        return;
    }
    const auto now = read_monotonic_ns();
    if (now >= end_deadline) {
        next_packet.reset();
        return;
    }
    if (now < *next_packet) {
        return;
    }

    const auto& test = *generator_config;
    if (counters.generated > UINT32_MAX) {
        throw std::overflow_error("TEST_DATA sequence would wrap");
    }
    protocol_message_t message{};
    message.type = PROTOCOL_TEST_DATA;
    auto& data = message.body.test_data;
    data.length = static_cast<std::uint16_t>(test.packet_size_bytes - PROTOCOL_TEST_DATA_HEADER_SIZE);
    data.seq_id = static_cast<std::uint32_t>(counters.generated);
    data.sta_tag = config.sta_tag;
    data.tx_timestamp_ns = read_realtime_ns();
    const auto size = protocol_encode(&message, tx_buffer.data(), tx_buffer.size());
    if (size != test.packet_size_bytes) {
        throw std::runtime_error("Could not encode configured TEST_DATA payload");
    }
    if (read_monotonic_ns() >= end_deadline) {
        next_packet.reset();
        return;
    }
    ++counters.generated;
    if (send_datagram({config.server_ipv4, PROTOCOL_SERVER_PORT}, tx_buffer.data(), size)) {
        ++counters.submitted;
    }

    const auto after_send = read_monotonic_ns();
    if (after_send >= end_deadline) {
        next_packet.reset();
        return;
    }
    // Use the original start and skip missed slots, rather than drifting or bursting.
    // Protocol v2 limits duration and rate to uint16_t, keeping both products in uint64_t.
    const auto rate = static_cast<std::uint64_t>(test.packet_rate_hz);
    const auto slot = (after_send - start_deadline) * rate / ns_per_second + 1;
    const auto offset = (slot * ns_per_second + rate - 1) / rate;
    if (offset >= end_deadline - start_deadline) {
        next_packet.reset();
    } else {
        next_packet = start_deadline + offset;
    }
}

bool ClientAdapter::network_init(void* context) noexcept
{
    auto& self = *static_cast<ClientAdapter*>(context);
    try {
        client_event_t event{};
        event.type = CLIENT_EVENT_NETWORK_READY;
        self.defer(event);
        return true;
    } catch (...) {
        self.remember_error();
        return false;
    }
}

bool ClientAdapter::send_control(void* context, client_endpoint_t destination,
                                 const uint8_t* bytes, size_t size) noexcept
{
    return static_cast<ClientAdapter*>(context)->send_datagram(destination, bytes, size);
}

bool ClientAdapter::ptp_start(void* context) noexcept
{
    auto& self = *static_cast<ClientAdapter*>(context);
    try {
        (void)read_realtime_ns();
        client_event_t event{};
        event.type = CLIENT_EVENT_PTP_READY;
        self.defer(event);
        self.ptp_ready = true;
        std::fputs("Registered; simulated PTP ready (CLOCK_REALTIME)\n", stderr);
        return true;
    } catch (...) {
        self.remember_error();
        return false;
    }
}

uint64_t ClientAdapter::monotonic_now_ns(void* context) noexcept
{
    try {
        return read_monotonic_ns();
    } catch (...) {
        static_cast<ClientAdapter*>(context)->remember_error();
        return 0;
    }
}

bool ClientAdapter::synchronized_now_ns(void* context, int64_t* result) noexcept
{
    auto& self = *static_cast<ClientAdapter*>(context);
    if (!self.ptp_ready) {
        return false;
    }
    try {
        *result = read_realtime_ns();
        return true;
    } catch (...) {
        self.remember_error();
        return false;
    }
}

bool ClientAdapter::timer_arm(void* context, client_timer_t timer, uint64_t deadline) noexcept
{
    auto& self = *static_cast<ClientAdapter*>(context);
    self.timers[static_cast<size_t>(timer)] = deadline;
    return true;
}

void ClientAdapter::timer_cancel(void* context, client_timer_t timer) noexcept
{
    static_cast<ClientAdapter*>(context)->timers[static_cast<size_t>(timer)].reset();
}

client_configure_result_t ClientAdapter::generator_configure(void* context,
                                                             const protocol_start_test_t* test) noexcept
{
    auto& self = *static_cast<ClientAdapter*>(context);
    self.generator_config = *test;
    self.counters = {};
    std::fprintf(stderr, "Configured: start %lld ns, %u s, %u Hz, %u B UDP payload\n",
                 static_cast<long long>(test->start_time_ns), static_cast<unsigned>(test->duration_s),
                 static_cast<unsigned>(test->packet_rate_hz), static_cast<unsigned>(test->packet_size_bytes));
    return CLIENT_CONFIGURED;
}

bool ClientAdapter::generator_start(void* context, const protocol_start_test_t* test,
                                     uint64_t end) noexcept
{
    auto& self = *static_cast<ClientAdapter*>(context);
    self.end_deadline = end;
    const auto duration = static_cast<std::uint64_t>(test->duration_s) * ns_per_second;
    self.start_deadline = end - duration;
    self.next_packet = self.start_deadline;
    std::fputs("Generator started\n", stderr);
    return true;
}

bool ClientAdapter::generator_stop(void* context) noexcept
{
    auto& self = *static_cast<ClientAdapter*>(context);
    try {
        self.next_packet.reset();
        self.generator_config.reset();
        client_event_t event{};
        event.type = CLIENT_EVENT_GENERATOR_DONE;
        event.data.final_counters = self.counters;
        self.defer(event);
        std::fprintf(stderr, "Generator complete: generated=%llu submitted=%llu\n",
                     static_cast<unsigned long long>(self.counters.generated),
                     static_cast<unsigned long long>(self.counters.submitted));
        return true;
    } catch (...) {
        self.remember_error();
        return false;
    }
}

bool ClientAdapter::reset_services(void* context) noexcept
{
    auto& self = *static_cast<ClientAdapter*>(context);
    try {
        std::fputs("REINIT received; resetting Linux STA services\n", stderr);
        self.timers = {};
        self.local_event.reset();
        self.ptp_ready = false;
        self.next_packet.reset();
        self.generator_config.reset();
        self.counters = {};
        self.start_deadline = 0;
        self.end_deadline = 0;
        // Reopening drops buffered datagrams from the abandoned experiment.
        self.close_socket();
        self.open_socket();
        return true;
    } catch (...) {
        self.remember_error();
        return false;
    }
}
