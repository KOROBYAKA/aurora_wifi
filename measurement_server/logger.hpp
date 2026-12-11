#ifndef AURORA_MEASUREMENT_LOGGER_HPP
#define AURORA_MEASUREMENT_LOGGER_HPP

#include <array>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "../protocol/server.h"
#include "message_queue.hpp"

enum class OutputFormat {
    CSV
};

struct LoggerConfig {
    std::string output_path;
    std::int64_t start_time_ns;
    OutputFormat output_format;
};

using LoggerQueue = Message_Queue<server_measurement_t>;

void logger_init(LoggerConfig config, LoggerQueue& msg_q);

class Logger {
public:
    Logger(LoggerConfig config, LoggerQueue& msg_q);
    void work_loop();

private:
    struct MeasurementRecord {
        std::string sta_name;
        std::int64_t latency_ns;
        std::int64_t rx_test_time_ns;
        std::uint32_t seq_id;
    };

    void process_measurement(const server_measurement_t& msg);
    std::string get_sta_name(std::uint32_t ipv4, std::uint8_t tag);
    void serialize();
    void record_csv();

    const LoggerConfig config;
    LoggerQueue& msg_q;
    std::vector<MeasurementRecord> measurements;
    std::unordered_map<std::uint32_t, std::string> sta_names;
    std::uint32_t next_sta_index = 0;
    std::array<std::uint64_t, 256> next_tag_suffix{};
};

#endif
