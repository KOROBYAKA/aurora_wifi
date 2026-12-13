#include "client_adapter.hpp"

#include <CLI/CLI.hpp>
#include <arpa/inet.h>

#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>

namespace {

std::uint32_t parse_ipv4(const std::string& value, const char* option, bool wildcard)
{
    in_addr address{};
    if (::inet_pton(AF_INET, value.c_str(), &address) != 1) {
        throw CLI::ValidationError(option, "expected a dotted-decimal IPv4 address");
    }
    const auto host = ntohl(address.s_addr);
    if (wildcard && host == INADDR_ANY) {
        return host;
    }
    if ((host >> 24) == 0 || (host >> 28) >= 0xe) {
        throw CLI::ValidationError(option, "expected a unicast IPv4 address");
    }
    return host;
}

} // namespace

int main(int argc, char** argv)
{
    CLI::App app{"AURORA Linux measurement client (simulated PTP)"};
    std::string server_ip;
    std::string bind_ip = "0.0.0.0";
    int tag = 0;
    app.add_option("--server-ip", server_ip, "Measurement Server IPv4 address")->required();
    app.add_option("--bind-ip", bind_ip, "Local IPv4 interface address (default: wildcard)");
    app.add_option("--tag", tag, "STA tag (default: 0)")->check(CLI::Range(0, 255));

    try {
        app.parse(argc, argv);
        ClientAdapter adapter({parse_ipv4(server_ip, "--server-ip", false),
                               parse_ipv4(bind_ip, "--bind-ip", true),
                               static_cast<std::uint8_t>(tag)});
        adapter.work_loop();
        return EXIT_SUCCESS;
    } catch (const CLI::ParseError& error) {
        return app.exit(error);
    } catch (const std::exception& error) {
        std::cerr << "Client error: " << error.what() << '\n';
    } catch (...) {
        std::cerr << "Client error: unknown exception\n";
    }
    return EXIT_FAILURE;
}
