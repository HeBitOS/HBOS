#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

static const uint16_t test_port = 39092;
static int shared_eventfd = -1;
static const int eventfd_writers = 4;
static const int eventfd_writes_each = 2048;

static void *write_eventfd_many(void *unused) {
    (void)unused;
    uint64_t one = 1;
    for (int i = 0; i < eventfd_writes_each; i++) {
        if (write(shared_eventfd, &one, sizeof(one)) != sizeof(one))
            return (void *)(intptr_t)1;
    }
    return NULL;
}

static void *run_client(void *unused) {
    (void)unused;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return (void *)(intptr_t)1;
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_port = htons(test_port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, (struct sockaddr *)&address, sizeof(address)) < 0) {
        close(fd);
        return (void *)(intptr_t)2;
    }
    if (send(fd, "ping", 4, 0) != 4) {
        close(fd);
        return (void *)(intptr_t)3;
    }
    char reply[4];
    if (recv(fd, reply, sizeof(reply), MSG_WAITALL) != 4 ||
        memcmp(reply, "pong", 4) != 0) {
        close(fd);
        return (void *)(intptr_t)4;
    }
    close(fd);
    return NULL;
}

int main(void) {
    alarm(20);
    int server = socket(AF_INET, SOCK_STREAM, 0);
    if (server < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL socket errno=%d\n", errno);
        return 1;
    }

    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_port = htons(test_port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(server, (struct sockaddr *)&address, sizeof(address)) < 0 ||
        listen(server, 4) < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL bind/listen errno=%d\n", errno);
        close(server);
        return 2;
    }

    int epoll_fd = epoll_create(1);
    if (epoll_fd < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL epoll_create errno=%d\n", errno);
        close(server);
        return 3;
    }
    struct epoll_event watch = {0};
    watch.events = EPOLLIN;
    watch.data.fd = server;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, server, &watch) < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL epoll_ctl errno=%d\n", errno);
        close(epoll_fd);
        close(server);
        return 4;
    }
    int wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL eventfd errno=%d\n", errno);
        close(epoll_fd);
        close(server);
        return 18;
    }
    shared_eventfd = wake_fd;
    struct epoll_event wake_watch = {0};
    wake_watch.events = EPOLLIN;
    wake_watch.data.fd = wake_fd;
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, wake_fd, &wake_watch) < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL eventfd epoll_ctl errno=%d\n", errno);
        close(wake_fd);
        close(epoll_fd);
        close(server);
        return 19;
    }
    int outer_epoll_fd = epoll_create1(0);
    if (outer_epoll_fd < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL outer epoll_create errno=%d\n", errno);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 10;
    }
    struct epoll_event nested_watch = {0};
    nested_watch.events = EPOLLIN;
    nested_watch.data.fd = epoll_fd;
    if (epoll_ctl(outer_epoll_fd, EPOLL_CTL_ADD, epoll_fd, &nested_watch) < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL nested epoll_ctl errno=%d\n", errno);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 11;
    }

    int edge_pipe[2];
    if (pipe(edge_pipe) < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL edge pipe errno=%d\n", errno);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 13;
    }
    struct epoll_event edge_watch = {0};
    edge_watch.events = EPOLLOUT | EPOLLET;
    edge_watch.data.fd = edge_pipe[1];
    if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, edge_pipe[1], &edge_watch) < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL edge epoll_ctl errno=%d\n", errno);
        close(edge_pipe[0]);
        close(edge_pipe[1]);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 14;
    }

    uint64_t wake_value = 3;
    if (write(wake_fd, &wake_value, sizeof(wake_value)) != sizeof(wake_value)) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL eventfd write errno=%d\n", errno);
        close(edge_pipe[0]);
        close(edge_pipe[1]);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 20;
    }
    pthread_t writers[eventfd_writers];
    for (int i = 0; i < eventfd_writers; i++) {
        int error = pthread_create(&writers[i], NULL, write_eventfd_many, NULL);
        if (error) {
            printf("HBOS_LOOPBACK_EPOLL: FAIL eventfd pthread_create=%d\n", error);
            close(edge_pipe[0]); close(edge_pipe[1]); close(outer_epoll_fd);
            close(epoll_fd); close(server); close(wake_fd);
            return 21;
        }
    }
    for (int i = 0; i < eventfd_writers; i++) {
        void *writer_result = NULL;
        int error = pthread_join(writers[i], &writer_result);
        if (error || writer_result) {
            printf("HBOS_LOOPBACK_EPOLL: FAIL eventfd writer=%d join=%d\n",
                   (int)(intptr_t)writer_result, error);
            close(edge_pipe[0]); close(edge_pipe[1]); close(outer_epoll_fd);
            close(epoll_fd); close(server); close(wake_fd);
            return 22;
        }
    }
    wake_value += (uint64_t)eventfd_writers * eventfd_writes_each;

    struct epoll_event ready = {0};
    int count = epoll_wait(outer_epoll_fd, &ready, 1, 1000);
    if (count != 1 || ready.data.fd != epoll_fd || !(ready.events & EPOLLIN)) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL initial outer wait count=%d errno=%d events=0x%x\n",
               count, errno, ready.events);
        close(edge_pipe[0]);
        close(edge_pipe[1]);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 15;
    }
    struct epoll_event inner_ready[4] = {0};
    count = epoll_wait(epoll_fd, inner_ready, 4, 1000);
    int saw_edge = 0, saw_eventfd = 0;
    for (int i = 0; i < count; i++) {
        if (inner_ready[i].data.fd == edge_pipe[1] &&
            (inner_ready[i].events & EPOLLOUT)) saw_edge = 1;
        if (inner_ready[i].data.fd == wake_fd &&
            (inner_ready[i].events & EPOLLIN)) saw_eventfd = 1;
    }
    uint64_t drained = 0;
    if (!saw_edge || !saw_eventfd ||
        read(wake_fd, &drained, sizeof(drained)) != sizeof(drained) ||
        drained != wake_value) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL inner drain count=%d errno=%d edge=%d eventfd=%d value=%llu\n",
               count, errno, saw_edge, saw_eventfd,
               (unsigned long long)drained);
        close(edge_pipe[0]);
        close(edge_pipe[1]);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 16;
    }
    count = epoll_wait(outer_epoll_fd, &ready, 1, 0);
    if (count != 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL stale nested edge count=%d events=0x%x\n",
               count, ready.events);
        close(edge_pipe[0]);
        close(edge_pipe[1]);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 17;
    }

    pthread_t client;
    int error = pthread_create(&client, NULL, run_client, NULL);
    if (error) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL pthread_create error=%d\n", error);
        close(edge_pipe[0]);
        close(edge_pipe[1]);
        close(epoll_fd);
        close(outer_epoll_fd);
        close(server);
        close(wake_fd);
        return 5;
    }

    memset(&ready, 0, sizeof(ready));
    count = epoll_wait(outer_epoll_fd, &ready, 1, 10000);
    if (count != 1 || ready.data.fd != epoll_fd || !(ready.events & EPOLLIN)) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL outer wait count=%d errno=%d events=0x%x data=%d\n",
               count, errno, ready.events, ready.data.fd);
        pthread_join(client, NULL);
        close(edge_pipe[0]);
        close(edge_pipe[1]);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 6;
    }
    memset(&ready, 0, sizeof(ready));
    count = epoll_wait(epoll_fd, &ready, 1, 10000);
    if (count != 1 || ready.data.fd != server || !(ready.events & EPOLLIN)) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL inner wait count=%d errno=%d events=0x%x data=%d\n",
               count, errno, ready.events, ready.data.fd);
        pthread_join(client, NULL);
        close(edge_pipe[0]);
        close(edge_pipe[1]);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 12;
    }

    int accepted = accept(server, NULL, NULL);
    if (accepted < 0) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL accept errno=%d\n", errno);
        pthread_join(client, NULL);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 7;
    }
    char request[4];
    if (recv(accepted, request, sizeof(request), MSG_WAITALL) != 4 ||
        memcmp(request, "ping", 4) != 0 || send(accepted, "pong", 4, 0) != 4) {
        puts("HBOS_LOOPBACK_EPOLL: FAIL data exchange");
        close(accepted);
        pthread_join(client, NULL);
        close(edge_pipe[0]);
        close(edge_pipe[1]);
        close(outer_epoll_fd);
        close(epoll_fd);
        close(server);
        close(wake_fd);
        return 8;
    }
    close(accepted);
    close(edge_pipe[0]);
    close(edge_pipe[1]);
    close(outer_epoll_fd);
    close(server);
    close(epoll_fd);
    close(wake_fd);

    void *client_result = NULL;
    error = pthread_join(client, &client_result);
    if (error || client_result) {
        printf("HBOS_LOOPBACK_EPOLL: FAIL client result=%ld join=%d\n",
               (long)(intptr_t)client_result, error);
        return 9;
    }
    puts("HBOS_LOOPBACK_EPOLL: PASS (nested EPOLLET/eventfd, concurrent eventfd writes, IPv4 accept/send/recv)");
    return 0;
}
