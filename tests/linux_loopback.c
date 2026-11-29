#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static const uint16_t test_port = 39091;

static int run_client(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return 1;
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_port = htons(test_port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        close(fd);
        return 2;
    }
    if (send(fd, "ping", 4, 0) != 4) {
        close(fd);
        return 3;
    }
    char reply[4];
    if (recv(fd, reply, sizeof(reply), MSG_WAITALL) != 4 ||
        memcmp(reply, "pong", 4) != 0) {
        close(fd);
        return 4;
    }
    char extra;
    if (recv(fd, &extra, sizeof(extra), 0) != 0) {
        close(fd);
        return 9;
    }
    close(fd);
    return 0;
}

int main(void) {
    alarm(20);
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        printf("HBOS_LOOPBACK: FAIL socket errno=%d\n", errno);
        return 1;
    }
    int reuse = 1;
    (void)setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_port = htons(test_port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(server, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        listen(server, 4) < 0) {
        printf("HBOS_LOOPBACK: FAIL bind/listen errno=%d\n", errno);
        close(server);
        return 2;
    }
    int epoll_fd = epoll_create(1);
    if (epoll_fd < 0) {
        printf("HBOS_LOOPBACK: FAIL epoll_create errno=%d\n", errno);
        close(server);
        return 7;
    }
    struct epoll_event watch = {0};
    watch.events = EPOLLIN;
    watch.data.fd = server;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, server, &watch) < 0) {
        printf("HBOS_LOOPBACK: FAIL epoll_ctl errno=%d\n", errno);
        close(epoll_fd);
        close(server);
        return 8;
    }
    pid_t child = fork();
    if (child < 0) {
        printf("HBOS_LOOPBACK: FAIL fork errno=%d\n", errno);
        close(epoll_fd);
        close(server);
        return 3;
    }
    if (child == 0) {
        close(epoll_fd);
        close(server);
        _exit(run_client());
    }
    struct epoll_event ready = {0};
    int ready_count = epoll_wait(epoll_fd, &ready, 1, 10000);
    if (ready_count != 1 || ready.data.fd != server ||
        !(ready.events & EPOLLIN)) {
        printf("HBOS_LOOPBACK: FAIL epoll_wait count=%d errno=%d events=0x%x\n",
               ready_count, errno, ready.events);
        close(epoll_fd);
        close(server);
        (void)waitpid(child, NULL, 0);
        return 9;
    }
    int accepted = accept(server, NULL, NULL);
    if (accepted < 0) {
        printf("HBOS_LOOPBACK: FAIL accept errno=%d\n", errno);
        (void)waitpid(child, NULL, 0);
        close(epoll_fd);
        close(server);
        return 4;
    }
    char request[4];
    if (recv(accepted, request, sizeof(request), MSG_WAITALL) != 4 ||
        memcmp(request, "ping", 4) != 0 || send(accepted, "pong", 4, 0) != 4) {
        close(accepted);
        close(epoll_fd);
        close(server);
        (void)waitpid(child, NULL, 0);
        puts("HBOS_LOOPBACK: FAIL server data exchange");
        return 5;
    }
    close(accepted);
    close(epoll_fd);
    close(server);
    int status = 0;
    if (waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("HBOS_LOOPBACK: FAIL child status=0x%x\n", status);
        return 6;
    }
    puts("HBOS_LOOPBACK: PASS (forked IPv4 epoll/listen/connect/accept/send/recv)");
    return 0;
}
