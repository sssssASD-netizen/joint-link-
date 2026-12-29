#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <poll.h>
#include <string>
#include <vector>

// 单个已连接的远程 TCP 客户端（每个客户端自带独立的半包拼行缓冲）
struct TcpClient {
    int fd = -1;
    std::string rx_line;
    bool dropping = false;
};

// 非阻塞单线程 TCP 服务：接入主循环的 poll()，提供遥控指令接收与状态广播
class TcpServer {
public:
    using CommandCallback = std::function<bool(const std::string& cmd_line)>;

    TcpServer() = default;
    ~TcpServer();

    TcpServer(const TcpServer&) = delete;
    TcpServer& operator=(const TcpServer&) = delete;

    // 绑定并监听指定端口（0 表示不开启网络服务）
    bool start(std::uint16_t port);
    void stop();

    // 把 listen_fd 与所有 client_fd 追加进 poll 监听列表
    void append_pollfds(std::vector<struct pollfd>& pfds) const;

    // 处理 poll 返回后的网络事件（start_idx 为 pfds 中 TCP 部分的起始下标）
    // 返回 false 表示下层串口写入失败，需要触发串口重连
    bool handle_events(const std::vector<struct pollfd>& pfds,
                       std::size_t start_idx,
                       const CommandCallback& on_cmd);

    // 把一条合法状态行广播给所有在线客户端（自动附带 '\n'）
    void broadcast_line(const std::string& line);

private:
    void accept_all();
    void close_client_at(std::size_t index);

    int listen_fd_ = -1;
    std::vector<TcpClient> clients_;
};
