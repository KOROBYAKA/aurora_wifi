#include "cli.hpp"

#include <cstdint>
#include <limits>

#include <CLI/CLI.hpp>

cli_args parse_args(CLI::App& app, int argc, char** argv)
{
    constexpr int max_uint16 = std::numeric_limits<std::uint16_t>::max();
    const CLI::Range uint16_range(1, max_uint16);

    const auto* sta_num = app.add_option("-n,--sta_num", "Wi-Fi STA number for test")
        ->check(uint16_range)->required();
    const auto* duration = app.add_option("-d,--duration", "Test duration [s]")
        ->check(uint16_range)->required();
    const auto* packet_rate = app.add_option("-f,--packet_rate", "STA packet rate [Hz]")
        ->check(uint16_range)->required();
    const auto* payload_size = app.add_option("-s,--payload_size", "UDP payload size [B]")
        ->check(CLI::Range(static_cast<int>(PROTOCOL_TEST_DATA_HEADER_SIZE),
                          static_cast<int>(PROTOCOL_MAX_UDP_PAYLOAD)))->required();
    const auto* output = app.add_option("-o,--output", "CSV output path")
        ->type_name("PATH")->required();
    constexpr auto max_interval_ms =
        std::numeric_limits<std::uint64_t>::max() / UINT64_C(1000000);
    std::uint64_t ptp_sync_interval_ms = 0;
    app.add_option("--ptp-sync-interval-ms", ptp_sync_interval_ms,
                   "PTP resynchronization dispatch interval [ms] (0 disables)")
        ->check(CLI::Range(std::uint64_t{0}, max_interval_ms));

    app.parse(argc, argv);

    cli_args args{server_default_config(), output->as<std::string>()};
    if (args.output_path.empty()) {
        throw CLI::ValidationError("--output", "path must not be empty");
    }

    args.protocol_config.expected_sta_count = sta_num->as<std::uint16_t>();
    args.protocol_config.duration_s = duration->as<std::uint16_t>();
    args.protocol_config.packet_rate_hz = packet_rate->as<std::uint16_t>();
    args.protocol_config.packet_size_bytes = payload_size->as<std::uint16_t>();
    args.protocol_config.ptp_sync_interval_ns =
        ptp_sync_interval_ms * UINT64_C(1000000);
    return args;
}
