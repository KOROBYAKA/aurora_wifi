#include "logger.hpp"

#include <filesystem>
#include <fstream>
#include <limits>
#include <locale>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace {

std::int64_t checked_subtract(std::int64_t lhs, std::int64_t rhs, const char* field)
{
    using Limits = std::numeric_limits<std::int64_t>;
    if ((rhs > 0 && lhs < Limits::min() + rhs) ||
        (rhs < 0 && lhs > Limits::max() + rhs)) {
        throw std::overflow_error(std::string("Logger: timestamp subtraction overflow for ") + field);
    }
    return lhs - rhs;
}

} // namespace

void logger_init(LoggerConfig config, LoggerQueue& msg_q)
{
    Logger logger(std::move(config), msg_q);
    logger.work_loop();
}

Logger::Logger(LoggerConfig config_arg, LoggerQueue& queue)
    : config(std::move(config_arg)), msg_q(queue)
{
    if (config.output_path.empty()) {
        throw std::invalid_argument("Logger: output path is empty");
    }
}

void Logger::work_loop()
{
    while (const auto message = msg_q.pop()) {
        process_measurement(*message);
    }
    serialize();
}

void Logger::process_measurement(const server_measurement_t& msg)
{
    const auto latency = checked_subtract(msg.rx_timestamp_ns, msg.tx_timestamp_ns, "latency_ns");
    const auto relative_time = checked_subtract(msg.rx_timestamp_ns, config.start_time_ns,
                                               "rx_test_time_ns");
    measurements.push_back({get_sta_name(msg.src_ipv4, msg.sta_tag), latency, relative_time,
                            msg.seq_id});
}

std::string Logger::get_sta_name(std::uint32_t ipv4, std::uint8_t tag)
{
    const auto existing = sta_names.find(ipv4);
    if (existing != sta_names.end()) {
        return existing->second;
    }

    std::string name;
    if (tag == 0) {
        name = "sta_" + std::to_string(next_sta_index++);
    } else {
        name = "tagged_" + std::to_string(static_cast<unsigned>(tag));
        const auto suffix = next_tag_suffix[tag]++;
        if (suffix != 0) {
            name += '_' + std::to_string(suffix);
        }
    }
    return sta_names.emplace(ipv4, std::move(name)).first->second;
}

void Logger::serialize()
{
    switch (config.output_format) {
    case OutputFormat::CSV:
        record_csv();
        return;
    }
    throw std::invalid_argument("Logger: unsupported output format");
}

void Logger::record_csv()
{
    const std::filesystem::path path(config.output_path);
    const auto parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code error;
        std::filesystem::create_directories(parent, error);
        if (error) {
            throw std::runtime_error("Logger: cannot create output directories '" + parent.string() +
                                     "': " + error.message());
        }
    }

    std::ofstream output(path, std::ios::binary);
    if (!output) {
        throw std::runtime_error("Logger: cannot open CSV '" + config.output_path + "'");
    }
    output.imbue(std::locale::classic());
    output << "sta_name,latency_ns,rx_test_time_ns,seq_id\n";
    for (const auto& record : measurements) {
        output << record.sta_name << ',' << record.latency_ns << ','
               << record.rx_test_time_ns << ',' << record.seq_id << '\n';
    }
    if (!output) {
        throw std::runtime_error("Logger: cannot write CSV '" + config.output_path + "'");
    }
    output.flush();
    if (!output) {
        throw std::runtime_error("Logger: cannot flush CSV '" + config.output_path + "'");
    }
    output.close();
    if (!output) {
        throw std::runtime_error("Logger: cannot close CSV '" + config.output_path + "'");
    }
}
