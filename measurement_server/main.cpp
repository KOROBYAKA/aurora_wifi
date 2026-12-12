#include <cstdlib>
#include <exception>
#include <iostream>
#include <utility>

#include <CLI/CLI.hpp>

#include "cli.hpp"
#include "controller.hpp"

int main(int argc, char** argv)
{
    CLI::App app{"Wi-Fi measurement server"};
    try {
        auto args = parse_args(app, argc, argv);
        ControllerConfig config{args.protocol_config, std::move(args.output_path), OutputFormat::CSV};
        Controller controller{std::move(config)};
        controller.work_loop();
        return EXIT_SUCCESS;
    } catch (const CLI::ParseError& error) {
        return app.exit(error);
    } catch (const std::exception& error) {
        std::cerr << "Server error: " << error.what() << '\n';
        return EXIT_FAILURE;
    } catch (...) {
        std::cerr << "Server error: unknown exception\n";
        return EXIT_FAILURE;
    }
}
