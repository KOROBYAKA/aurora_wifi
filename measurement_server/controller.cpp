#include "controller.hpp"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace {

constexpr std::int64_t ns_per_second = 1000000000;
constexpr std::uint64_t ns_per_millisecond = 1000000;
constexpr std::array timer_events{
    SERVER_EVENT_RETRY_TIMEOUT, SERVER_EVENT_START_TIME_REACHED, SERVER_EVENT_RX_CUTOFF,
    SERVER_EVENT_PTP_SYNC
};

[[noreturn]] void fail_system(const char* operation, int error)
{
    throw std::system_error(error, std::generic_category(), operation);
}

timespec read_clock(clockid_t clock, const char* operation)
{
    timespec stamp{};
    if (::clock_gettime(clock, &stamp) == -1) {
        fail_system(operation, errno);
    }
    return stamp;
}

bool valid_fraction(const timespec& stamp) noexcept
{
    return stamp.tv_nsec >= 0 && stamp.tv_nsec < ns_per_second;
}

std::uint64_t read_monotonic_ns()
{
    const auto stamp = read_clock(CLOCK_MONOTONIC, "clock_gettime(CLOCK_MONOTONIC)");
    if (!valid_fraction(stamp) || stamp.tv_sec < 0) {
        throw std::runtime_error("Invalid CLOCK_MONOTONIC timestamp");
    }
    const auto seconds = static_cast<std::uint64_t>(stamp.tv_sec);
    const auto fraction = static_cast<std::uint64_t>(stamp.tv_nsec);
    if (seconds > (std::numeric_limits<std::uint64_t>::max() - fraction) / ns_per_second) {
        throw std::overflow_error("CLOCK_MONOTONIC timestamp exceeds uint64_t nanoseconds");
    }
    return seconds * ns_per_second + fraction;
}

bool to_realtime_ns(const timespec& stamp, std::int64_t& result) noexcept
{
    constexpr auto min = std::numeric_limits<std::int64_t>::min();
    constexpr auto max = std::numeric_limits<std::int64_t>::max();
    if (!valid_fraction(stamp) || stamp.tv_sec < min / ns_per_second - 1 ||
        stamp.tv_sec > max / ns_per_second) {
        return false;
    }

    const auto seconds = static_cast<std::int64_t>(stamp.tv_sec);
    if (seconds < 0) {
        // Shift one second into the fraction so the product itself cannot underflow.
        const auto base = (seconds + 1) * ns_per_second;
        const auto fraction = stamp.tv_nsec - ns_per_second;
        if (base < min - fraction) {
            return false;
        }
        result = base + fraction;
    } else {
        const auto base = seconds * ns_per_second;
        if (stamp.tv_nsec > max - base) {
            return false;
        }
        result = base + stamp.tv_nsec;
    }
    return true;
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

bool read_rx_timestamp(msghdr& message, std::int64_t& result) noexcept
{
    for (auto* cmsg = CMSG_FIRSTHDR(&message); cmsg; cmsg = CMSG_NXTHDR(&message, cmsg)) {
        if (cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_TIMESTAMPNS) {
            continue;
        }
        timespec stamp{};
        if (cmsg->cmsg_len != CMSG_LEN(sizeof(stamp))) {
            return false;
        }
        std::memcpy(&stamp, CMSG_DATA(cmsg), sizeof(stamp));
        return to_realtime_ns(stamp, result);
    }
    return false;
}

} // namespace

Controller::Controller(ControllerConfig config_arg) : config(std::move(config_arg)) {}

void Controller::work_loop()
{
    if (used) {
        throw std::logic_error("Controller can run only one experiment");
    }
    used = true;

    std::exception_ptr execution_error;
    try {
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
                handle_timers();
            }
        }
    } catch (...) {
        execution_error = std::current_exception();
    }

    shutdown();
    if (execution_error) {
        std::rethrow_exception(execution_error);
    }
    if (logger_error) {
        std::rethrow_exception(logger_error);
    }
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
    if (::setsockopt(socket_fd, SOL_SOCKET, SO_TIMESTAMPNS, &enabled, sizeof(enabled)) == -1) {
        fail_system("setsockopt(SO_TIMESTAMPNS)", errno);
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(PROTOCOL_SERVER_PORT);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (::bind(socket_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == -1) {
        fail_system("bind measurement UDP socket", errno);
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
    ops.realtime_now_ns = realtime_now_ns;
    ops.timer_arm = timer_arm;
    ops.timer_cancel = timer_cancel;
    ops.submit_measurement = submit_measurement;
    ops.experiment_finished = experiment_finished;
    check_protocol_status(server_init(&server, &ops, &config.protocol_config,
                                      stations.data(), stations.size()), "server_init");
}

void Controller::handle_rx()
{
    std::array<uint8_t, PROTOCOL_MAX_UDP_PAYLOAD> payload;
    alignas(cmsghdr) unsigned char ancillary[CMSG_SPACE(sizeof(timespec))]{};
    sockaddr_in source{};
    iovec data{payload.data(), payload.size()};
    msghdr message{};
    message.msg_name = &source;
    message.msg_namelen = sizeof(source);
    message.msg_iov = &data;
    message.msg_iovlen = 1;
    message.msg_control = ancillary;
    message.msg_controllen = sizeof(ancillary);

    const auto received = ::recvmsg(socket_fd, &message, 0);
    if (received == -1) {
        const int error = errno;
        if (error == EINTR || error == EAGAIN || error == EWOULDBLOCK) {
            return;
        }
        fail_system("recvmsg measurement UDP socket", error);
    }
    if ((message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
        message.msg_namelen < sizeof(source) || source.sin_family != AF_INET) {
        return;
    }

    server_event_t event{};
    event.type = SERVER_EVENT_RX_MESSAGE;
    event.rx.source = {ntohl(source.sin_addr.s_addr), ntohs(source.sin_port)};
    event.rx.payload_size = static_cast<size_t>(received);
    if (!read_rx_timestamp(message, event.rx.rx_timestamp_ns) ||
        !protocol_decode(payload.data(), event.rx.payload_size, &event.rx.message)) {
        return;
    }
    dispatch(event);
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

        // Dispatch only one snapshot; the handler may replace or cancel the others.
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
    check_protocol_status(server_handle_event(&server, &event), "server_handle_event");
    if (!logger_thread.joinable() && server_get_state(&server) >= SERVER_CONFIGURING) {
        start_logger();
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

void Controller::start_logger()
{
    LoggerConfig settings{config.output_path, server.start_time_ns, config.output_format};
    logger_thread = std::thread([this, settings = std::move(settings)]() mutable {
        try {
            logger_init(std::move(settings), msg_q);
        } catch (...) {
            logger_error = std::current_exception();
        }
    });
}

void Controller::shutdown()
{
    msg_q.close();
    if (logger_thread.joinable()) {
        logger_thread.join();
    }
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
        const auto sent = send_datagram(self.socket_fd, {INADDR_BROADCAST, port}, bytes, size);
        if (sent < 0 || static_cast<size_t>(sent) != size) {
            fail_system("send REINIT broadcast", sent < 0 ? errno : EIO);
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

bool Controller::realtime_now_ns(void* context, int64_t* result) noexcept
{
    try {
        if (!to_realtime_ns(read_clock(CLOCK_REALTIME, "clock_gettime(CLOCK_REALTIME)"), *result)) {
            throw std::overflow_error("Invalid or out-of-range CLOCK_REALTIME timestamp");
        }
        return true;
    } catch (...) {
        static_cast<Controller*>(context)->remember_callback_error();
        return false;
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

void Controller::submit_measurement(void* context, const server_measurement_t* measurement) noexcept
{
    auto& self = *static_cast<Controller*>(context);
    if (self.callback_error) {
        return;
    }
    try {
        if (!self.msg_q.push(*measurement)) {
            throw std::runtime_error("Logger queue is closed; cannot submit accepted measurement");
        }
    } catch (...) {
        self.remember_callback_error();
    }
}

void Controller::experiment_finished(void* context, const server_sta_t*, size_t) noexcept
{
    static_cast<Controller*>(context)->finished = true;
}
