#include "tcp_server.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstdio>
#include <iostream>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

TcpServer::~TcpServer()
{
    stop();
}

bool TcpServer::start(std::uint16_t port)
{
    if (port == 0) {
        return true;
    }

    // [内核网络栈] 创建 IPv4 TCP Socket，同时设 SOCK_NONBLOCK(非阻塞) 和 SOCK_CLOEXEC。
    listen_fd_ = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0) {
        std::perror("tcp socket");
        return false;
    }

    // [经典坑: SO_REUSEADDR] 允许复用处于 TIME_WAIT 状态的端口，
    // 防止 gateway Ctrl+C 退出后 1 分钟内重启报 Address already in use。
    int reuse = 1;
    if (setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
        std::perror("tcp setsockopt(SO_REUSEADDR)");
        stop();
        return false;
    }

    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY); // 监听本机所有网卡 (0.0.0.0)
    addr.sin_port = htons(port);              // 字节序转换: 主机小端 -> 网络大端

    if (bind(listen_fd_, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("tcp bind");
        stop();
        return false;
    }

    if (listen(listen_fd_, 8) < 0) {
        std::perror("tcp listen");
        stop();
        return false;
    }

    std::cout << "tcp server listening on 0.0.0.0:" << port << std::endl;
    return true;
}

void TcpServer::stop()
{
    for (const auto& client : clients_) {
        if (client.fd >= 0) {
            close(client.fd);
        }
    }
    clients_.clear();

    if (listen_fd_ >= 0) {
        close(listen_fd_);
        listen_fd_ = -1;
    }
}

void TcpServer::append_pollfds(std::vector<struct pollfd>& pfds) const
{
    if (listen_fd_ < 0) {
        return;
    }
    pfds.push_back({listen_fd_, POLLIN, 0});
    for (const auto& client : clients_) {
        pfds.push_back({client.fd, POLLIN, 0});
    }
}

void TcpServer::accept_all()
{
    while (true) {
        struct sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        // accept4 直接给新连接设非阻塞，省去额外 fcntl 系统调用
        const int client_fd = accept4(listen_fd_,
                                      reinterpret_cast<struct sockaddr*>(&peer),
                                      &peer_len,
                                      SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (client_fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break; // 全接完了
            }
            if (errno == EINTR) {
                continue;
            }
            std::perror("tcp accept");
            break;
        }

        char ip_buf[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &peer.sin_addr, ip_buf, sizeof(ip_buf));
        std::cout << "tcp client connected: " << ip_buf << ':' << ntohs(peer.sin_port)
                  << std::endl;
        clients_.push_back({client_fd, {}, false});
    }
}

void TcpServer::close_client_at(std::size_t index)
{
    if (index >= clients_.size()) {
        return;
    }
    if (clients_[index].fd >= 0) {
        close(clients_[index].fd);
    }
    clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(index));
}

bool TcpServer::handle_events(const std::vector<struct pollfd>& pfds,
                              std::size_t start_idx,
                              const CommandCallback& on_cmd)
{
    if (listen_fd_ < 0 || start_idx >= pfds.size()) {
        return true;
    }

    // 1. 先检查已知客户端事件（注意：倒序遍历或记录数量，避免与刚 accept 的新连接混在一起）
    const std::size_t existing_count = clients_.size();
    for (std::size_t i = existing_count; i > 0; --i) {
        const std::size_t client_idx = i - 1;
        const std::size_t poll_idx = start_idx + 1 + client_idx;
        if (poll_idx >= pfds.size()) {
            continue;
        }

        const short revents = pfds[poll_idx].revents;
        if (revents & (POLLERR | POLLHUP | POLLNVAL)) {
            std::cout << "tcp client disconnected\n";
            close_client_at(client_idx);
            continue;
        }
        if ((revents & POLLIN) == 0) {
            continue;
        }

        // [TCP 粘包/半包处理] TCP 是字节流，一次 recv 可能读到半条命令，也可能粘着多条命令。
        char buf[128];
        const ssize_t n = recv(clients_[client_idx].fd, buf, sizeof(buf), 0);
        if (n == 0) {
            std::cout << "tcp client closed\n";
            close_client_at(client_idx);
            continue;
        }
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                close_client_at(client_idx);
            }
            continue;
        }

        auto& client = clients_[client_idx];
        bool serial_ok = true;
        for (ssize_t j = 0; j < n; ++j) {
            const char c = buf[j];
            if (c == '\r') {
                continue;
            }
            if (c == '\n') {
                if (!client.dropping && !client.rx_line.empty()) {
                    if (on_cmd && !on_cmd(client.rx_line)) {
                        serial_ok = false;
                        break;
                    }
                }
                client.rx_line.clear();
                client.dropping = false;
            } else if (!client.dropping) {
                if (client.rx_line.size() < 64) {
                    client.rx_line.push_back(c);
                } else {
                    client.rx_line.clear();
                    client.dropping = true;
                }
            }
        }
        if (!serial_ok) {
            return false;
        }
    }

    // 2. 再处理 listen_fd 的新连接事件
    if (pfds[start_idx].revents & POLLIN) {
        accept_all();
    }

    return true;
}

void TcpServer::broadcast_line(const std::string& line)
{
    if (listen_fd_ < 0 || clients_.empty()) {
        return;
    }

    const std::string payload = line + '\n';
    for (std::size_t i = clients_.size(); i > 0; --i) {
        const std::size_t idx = i - 1;
        // [关键标志 MSG_NOSIGNAL] 若客户端已断开，防止内核发出 SIGPIPE 信号把整个 gateway 杀掉
        const ssize_t n = send(clients_[idx].fd,
                               payload.data(),
                               payload.size(),
                               MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // 客户端接收窗口满（慢客户端），本帧直接跳过，不阻塞串口实时心跳
                continue;
            }
            std::cout << "tcp client send failed, closing\n";
            close_client_at(idx);
        }
    }
}
