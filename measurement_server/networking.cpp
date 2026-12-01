#include <bits/stdc++.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <netinet/in.h>

#include "networking.hpp"

static int sockfd;
static char buffer[BUFF_SIZE];
static struct sockaddr_in servAddr{};
static int serverSocket;

int initialize_udp_sock(){
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == -1) {
        std::perror("socket");
        return -1;
    }

    servAddr.sin_family = AF_INET;
    servAddr.sin_port = htons(8080);
    servAddr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == -1) {
           std::perror("bind");
           ::close(fd);
           return -1;
       }

}
