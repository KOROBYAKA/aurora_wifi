#include <string>
#include <CLI/CLI.hpp>
#include <memory>
#include <cstdint>

struct cli_args {
    uint16_t sta_num;
    uint16_t test_duration_s;
    uint16_t packet_rate_hz;
    uint16_t payload_size_bytes;
};

std::unique_ptr<cli_args> parse_args(int argc, char** argv);
