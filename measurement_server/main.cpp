#include <string>
#include <stdio.h>
#include "cli.hpp"
#include <memory>

using namespace std;

int main(int argc, char **argv ){

    unique_ptr<cli_args> args = parse_args(argc, argv);

    return 0;
}
