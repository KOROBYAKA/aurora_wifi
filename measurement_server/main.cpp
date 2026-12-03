#include <memory>
#include "cli.hpp"
#include "networking.hpp"

using namespace std;

int main(int argc, char **argv ){
    //building struct with CLI args
    unique_ptr<cli_args> args = parse_args(argc, argv);

    //initializing networking UDP socket
    int sock_fd = initialize_udp_sock();

    //Instaniating controller


    return 0;
}
