#include "cli.hpp"

#include <cstdint>
#include <limits>

#include <CLI/CLI.hpp>

cli_args parse_args(CLI::App& app, int argc, char** argv)
{
    constexpr int max_uint16 = std::numeric_limits<std::uint16_t>::max();
    const CLI::Range uint16_range(1, max_uint16);

    cli_args args{server_default_config(), {}};

    const auto* interface = app.add_option("-i,--interface", args.interface,
                                           "Network interface to send control broadcasts from")
        ->required();
    const auto* sta_num = app.add_option("-n,--sta_num", "Wi-Fi STA number for test")
        ->check(uint16_range)->required();
    const auto* duration = app.add_option("-d,--duration", "Test duration [s]")
        ->check(uint16_range)->required();
    const auto* packet_rate = app.add_option("-f,--packet_rate", "STA packet rate [Hz]")
        ->check(uint16_range)->required();
    const auto* payload_size = app.add_option("-s,--payload_size", "UDP payload size [B]")
        ->check(CLI::Range(static_cast<int>(PROTOCOL_TEST_DATA_HEADER_SIZE),
                          static_cast<int>(PROTOCOL_MAX_UDP_PAYLOAD)))->required();
    const auto* start_delay = app.add_option("--start-delay-ms",
                                             "Relative test start delay [ms] (default 2000)")
        ->check(CLI::Range(static_cast<std::int64_t>(1),
                           static_cast<std::int64_t>(std::numeric_limits<std::uint32_t>::max())));

    app.parse(argc, argv);

    if (interface->as<std::string>().empty()) {
        throw CLI::ValidationError("--interface", "interface name must not be empty");
    }
    args.protocol_config.expected_sta_count = sta_num->as<std::uint16_t>();
    args.protocol_config.duration_s = duration->as<std::uint16_t>();
    args.protocol_config.packet_rate_hz = packet_rate->as<std::uint16_t>();
    args.protocol_config.packet_size_bytes = payload_size->as<std::uint16_t>();
    if (start_delay->count() != 0) {
        args.protocol_config.start_delay_ms = start_delay->as<std::uint32_t>();
    }
    return args;
}
