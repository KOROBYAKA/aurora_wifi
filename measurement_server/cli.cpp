#include <string>
#include <CLI/CLI.hpp>
#include "cli.hpp"

using namespace std;

unique_ptr<cli_args> parse_args(int argc, char** argv){
    //Instaniating App instance
    CLI::App app;
    //Allocating cli_args struct
    unique_ptr<cli_args> args = make_unique<cli_args>();

    app.add_option("-n,--sta_num",args->sta_num , "Wi-Fi STA number for test")
        ->required();
    app.add_option("-d,--duration", args->test_duration_s, "Test duration [s]")
        ->required();
    app.add_option("-f,--packet_rate", args->packet_rate_hz, "STA packet rate [Hz]")
        ->required();
    app.add_option("-s,--payload_size", args->payload_size_bytes ,"UDP payload size [B]")
        ->required();

    app.parse(argc, argv);
    return args;
};
