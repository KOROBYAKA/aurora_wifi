#ifndef AURORA_MEASUREMENT_CLI_HPP
#define AURORA_MEASUREMENT_CLI_HPP

#include <string>

#include "../protocol/server.h"

namespace CLI {
class App;
}

struct cli_args {
    server_config_t protocol_config;
    std::string output_path;
};

cli_args parse_args(CLI::App& app, int argc, char** argv);

#endif
