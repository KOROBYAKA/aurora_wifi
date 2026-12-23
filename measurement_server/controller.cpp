#include "controller.hpp"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace {

constexpr std::int64_t ns_per_second = 1000000000;
constexpr std::uint64_t ns_per_millisecond = 1000000;
constexpr std::array timer_events{
    SERVER_EVENT_START_TIME_REACHED, SERVER_EVENT_RX_CUTOFF,
    SERVER_EVENT_START_RETRY_TICK
};
static_assert(timer_events.size() == 3);

const char* state_name(server_state_t state) noexcept
{
    switch (state) {
    case SERVER_WAITING_FOR_ALL_STA: return "WAITING_FOR_ALL_STA";
    case SERVER_ARMED: return "ARMED";
    case SERVER_RUNNING: return "RUNNING";
    case SERVER_FINISHED: return "FINISHED";
    }
    return "UNKNOWN";
}

[[noreturn]] void fail_system(const char* operation, int error)
{
    throw std::system_error(error, std::generic_category(), operation);
}

std::uint64_t read_monotonic_ns()
{
    timespec stamp{};
    if (::clock_gettime(CLOCK_MONOTONIC, &stamp) == -1) {
        fail_system("clock_gettime(CLOCK_MONOTONIC)", errno);
    }
    if (stamp.tv_nsec < 0 || stamp.tv_nsec >= ns_per_second || stamp.tv_sec < 0) {
        throw std::runtime_error("Invalid CLOCK_MONOTONIC timestamp");
    }
    const auto seconds = static_cast<std::uint64_t>(stamp.tv_sec);
    const auto fraction = static_cast<std::uint64_t>(stamp.tv_nsec);
    if (seconds > (std::numeric_limits<std::uint64_t>::max() - fraction) / ns_per_second) {
        throw std::overflow_error("CLOCK_MONOTONIC timestamp exceeds uint64_t nanoseconds");
    }
    return seconds * ns_per_second + fraction;
}

ssize_t send_datagram(int fd, server_endpoint_t destination, const uint8_t* bytes,
                      size_t size) noexcept
{
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(destination.port);
    address.sin_addr.s_addr = htonl(destination.ipv4);

    ssize_t sent;
    do {
        sent = ::sendto(fd, bytes, size, 0, reinterpret_cast<const sockaddr*>(&address),
                        sizeof(address));
    } while (sent == -1 && errno == EINTR);
    return sent;
}

std::string format_ipv4(uint32_t host_order)
{
    const in_addr addr{htonl(host_order)};
    char text[INET_ADDRSTRLEN];
    if (!::inet_ntop(AF_INET, &addr, text, sizeof(text))) {
        fail_system("format IPv4 address", errno);
    }
    return text;
}

} // namespace

Controller::Controller(ControllerConfig config_arg) : config(std::move(config_arg)) {}

void Controller::work_loop()
{
    if (used) {
        throw std::logic_error("Controller can run only one experiment");
    }
    used = true;

    try {
        resolve_interface();
        init_socket();
        init_protocol();
        while (!finished) {
            handle_timers();
            if (finished) {
                break;
            }

            pollfd ready{socket_fd, POLLIN, 0};
            if (::poll(&ready, 1, get_poll_timeout()) == -1) {
                const int error = errno;
                if (error == EINTR) {
                    continue;
                }
                fail_system("poll UDP socket", error);
            }

            handle_timers();
            if (finished) {
                break;
            }
            if (ready.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                throw std::runtime_error("poll reported a UDP socket error (revents=" +
                                         std::to_string(ready.revents) + ")");
            }
            if (ready.revents & POLLIN) {
                handle_rx();
            }
        }
    } catch (...) {
        shutdown();
        throw;
    }

    shutdown();
    print_results();
}

void Controller::resolve_interface()
{
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) == -1) {
        fail_system("getifaddrs", errno);
    }

    bool found = false;
    bool has_broadcast = false;
    bool ambiguous = false;
    uint32_t addr = 0;
    uint32_t bcast = 0;

    for (const ifaddrs* it = list; it != nullptr; it = it->ifa_next) {
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET) {
            continue;
        }
        if (config.interface != it->ifa_name) {
            continue;
        }
        const auto this_addr = ntohl(reinterpret_cast<const sockaddr_in*>(it->ifa_addr)->sin_addr.s_addr);
        if (found && this_addr != addr) {
            ambiguous = true;
            continue;
        }
        if (!found) {
            found = true;
            addr = this_addr;
        }
        if ((it->ifa_flags & IFF_BROADCAST) && it->ifa_broadaddr) {
            const auto this_bcast = ntohl(
                reinterpret_cast<const sockaddr_in*>(it->ifa_broadaddr)->sin_addr.s_addr);
            if (has_broadcast && this_bcast != bcast) {
                ambiguous = true;
                continue;
            }
            has_broadcast = true;
            bcast = this_bcast;
        }
    }
    ::freeifaddrs(list);

    if (!found) {
        throw std::runtime_error("interface '" + config.interface +
                                 "' does not exist or has no IPv4 address");
    }
    if (!has_broadcast) {
        throw std::runtime_error("interface '" + config.interface +
                                 "' has no IPv4 broadcast address");
    }
    if (ambiguous) {
        throw std::runtime_error("interface '" + config.interface +
                                 "' has ambiguous IPv4 or broadcast configuration");
    }
    interface_ipv4 = addr;
    broadcast_ipv4 = bcast;
    std::clog << "Interface " << config.interface << ": source " << format_ipv4(interface_ipv4)
              << ", directed broadcast " << format_ipv4(broadcast_ipv4) << '\n';
}

void Controller::init_socket()
{
    socket_fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (socket_fd == -1) {
        fail_system("create UDP socket", errno);
    }
    const int enabled = 1;
    if (::setsockopt(socket_fd, SOL_SOCKET, SO_BROADCAST, &enabled, sizeof(enabled)) == -1) {
        fail_system("setsockopt(SO_BROADCAST)", errno);
    }
    /* Pin outgoing traffic to the chosen interface when permitted; harmless otherwise. */
    if (::setsockopt(socket_fd, SOL_SOCKET, SO_BINDTODEVICE,
                     config.interface.c_str(),
                     static_cast<socklen_t>(config.interface.size())) == -1) {
        const int error = errno;
        if (error != EPERM && error != EACCES && error != ENOPROTOOPT) {
            fail_system("setsockopt(SO_BINDTODEVICE)", error);
        }
        std::clog << "SO_BINDTODEVICE unavailable (errno=" << error
                  << "); binding to interface IPv4 only\n";
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(PROTOCOL_SERVER_PORT);
    address.sin_addr.s_addr = htonl(interface_ipv4);
    if (::bind(socket_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == -1) {
        fail_system("bind measurement UDP socket to interface IPv4", errno);
    }
}

void Controller::init_protocol()
{
    stations.resize(config.protocol_config.expected_sta_count);
    server_ops_t ops{};
    ops.context = this;
    ops.send_unicast = send_unicast;
    ops.send_broadcast = send_broadcast;
    ops.monotonic_now_ns = monotonic_now_ns;
    ops.timer_arm = timer_arm;
    ops.timer_cancel = timer_cancel;
    ops.experiment_finished = experiment_finished;
    check_protocol_status(server_init(&server, &ops, &config.protocol_config,
                                      stations.data(), stations.size()), "server_init");
    std::clog << "REINIT broadcast sent; waiting for " << stations.size() << " STA(s)\n";
}

void Controller::handle_rx()
{
    std::array<uint8_t, PROTOCOL_MAX_UDP_PAYLOAD> payload;
    while (!finished) {
        sockaddr_in source{};
        iovec data{payload.data(), payload.size()};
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
            fail_system("recvmsg measurement UDP socket", error);
        }
        if (!(message.msg_flags & MSG_TRUNC) &&
            message.msg_namelen >= sizeof(source) && source.sin_family == AF_INET) {
            server_event_t event{};
            event.type = SERVER_EVENT_RX_MESSAGE;
            event.rx.source = {ntohl(source.sin_addr.s_addr), ntohs(source.sin_port)};
            event.rx.payload_size = static_cast<size_t>(received);
            if (protocol_decode(payload.data(), event.rx.payload_size, &event.rx.message)) {
                dispatch(event);
            }
        }

        // Keep start and cutoff timers responsive even under continuous traffic.
        handle_timers();
    }
}

void Controller::handle_timers()
{
    while (!finished) {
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
        server_event_t event{};
        event.type = timer_events[*due];
        dispatch(event);
    }
}

int Controller::get_poll_timeout() const
{
    std::optional<std::uint64_t> earliest;
    for (const auto& timer : timers) {
        if (timer && (!earliest || *timer < *earliest)) {
            earliest = timer;
        }
    }
    if (!earliest) {
        return -1;
    }
    const auto now = read_monotonic_ns();
    if (*earliest <= now) {
        return 0;
    }
    const auto remaining = *earliest - now;
    const auto milliseconds = remaining / ns_per_millisecond + (remaining % ns_per_millisecond != 0);
    constexpr auto max_timeout = std::numeric_limits<int>::max();
    return milliseconds > static_cast<std::uint64_t>(max_timeout)
        ? max_timeout : static_cast<int>(milliseconds);
}

void Controller::dispatch(const server_event_t& event)
{
    const auto previous = server_get_state(&server);
    check_protocol_status(server_handle_event(&server, &event), "server_handle_event");
    const auto current = server_get_state(&server);
    if (previous != current) {
        std::clog << "Server state: " << state_name(previous) << " -> " << state_name(current)
                  << '\n';
        if (previous == SERVER_WAITING_FOR_ALL_STA && current == SERVER_ARMED) {
            std::clog << "START_TEST unicast retries started (start_delay_ms="
                      << config.protocol_config.start_delay_ms << ", retry_interval_ms="
                      << config.protocol_config.start_retry_interval_ms << ")\n";
        }
    }
}

void Controller::check_protocol_status(server_status_t status, const char* operation) const
{
    if (callback_error) {
        std::rethrow_exception(callback_error);
    }
    if (status != SERVER_OK) {
        throw std::runtime_error(std::string(operation) + ": protocol server failed");
    }
}

void Controller::print_results() const
{
    size_t count = 0;
    const auto* results = server_get_stations(&server, &count);
    std::cout << "Experiment finished: registered " << count << '/'
              << config.protocol_config.expected_sta_count << " STA(s)\n";
    size_t start_acked = 0;
    size_t with_report = 0;
    std::uint64_t total_generated = 0;
    std::uint64_t total_submitted = 0;
    std::uint64_t total_received = 0;
    for (size_t i = 0; i < count; ++i) {
        const auto& sta = results[i];
        std::cout << format_ipv4(sta.endpoint.ipv4)
                  << ": start_ack=" << (sta.start_acked ? "yes" : "NO")
                  << ", received=" << sta.received_count;
        if (sta.has_report) {
            std::cout << ", TEST_DONE generated=" << sta.report.generated
                      << ", submitted=" << sta.report.submitted;
            total_generated += sta.report.generated;
            total_submitted += sta.report.submitted;
            ++with_report;
        } else {
            std::cout << ", no TEST_DONE report";
        }
        std::cout << '\n';
        total_received += sta.received_count;
        if (sta.start_acked) ++start_acked;
    }
    std::cout << "Summary: start_acks=" << start_acked << '/' << count
              << ", final_reports=" << with_report << '/' << count
              << ", generated=" << total_generated
              << ", submitted=" << total_submitted
              << ", received_by_server=" << total_received << '\n';
}

void Controller::shutdown() noexcept
{
    if (socket_fd != -1) {
        ::close(socket_fd);
        socket_fd = -1;
    }
}

void Controller::remember_callback_error() noexcept
{
    if (!callback_error) {
        callback_error = std::current_exception();
    }
}

bool Controller::send_unicast(void* context, server_endpoint_t destination,
                              const uint8_t* bytes, size_t size) noexcept
{
    const auto& self = *static_cast<Controller*>(context);
    if (self.callback_error) {
        return false;
    }
    const auto sent = send_datagram(self.socket_fd, destination, bytes, size);
    return sent >= 0 && static_cast<size_t>(sent) == size;
}

bool Controller::send_broadcast(void* context, uint16_t port, const uint8_t* bytes,
                                size_t size) noexcept
{
    auto& self = *static_cast<Controller*>(context);
    try {
        const auto sent = send_datagram(self.socket_fd, {self.broadcast_ipv4, port}, bytes, size);
        if (sent < 0 || static_cast<size_t>(sent) != size) {
            fail_system("send directed broadcast", sent < 0 ? errno : EIO);
        }
        return true;
    } catch (...) {
        self.remember_callback_error();
        return false;
    }
}

uint64_t Controller::monotonic_now_ns(void* context) noexcept
{
    try {
        return read_monotonic_ns();
    } catch (...) {
        static_cast<Controller*>(context)->remember_callback_error();
        return 0;
    }
}

bool Controller::timer_arm(void* context, server_timer_t timer, uint64_t deadline) noexcept
{
    auto& self = *static_cast<Controller*>(context);
    if (self.callback_error) {
        return false;
    }
    self.timers[static_cast<size_t>(timer)] = deadline;
    return true;
}

void Controller::timer_cancel(void* context, server_timer_t timer) noexcept
{
    static_cast<Controller*>(context)->timers[static_cast<size_t>(timer)].reset();
}


void Controller::experiment_finished(void* context, const server_sta_t*, size_t) noexcept
{
    static_cast<Controller*>(context)->finished = true;
}
