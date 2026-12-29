#include "serial.hpp"
#include "status.hpp"
#include "tcp_server.hpp"
#include "proto.h"

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unistd.h>
#include <vector>

namespace {

// [内存布局: 全局 .data/.bss 段] 进程与信号处理函数共享的退出标志。
// volatile: 强制每次 while 都从虚拟内存重读，防止编译器把旧值缓存在 CPU 寄存器里。
// sig_atomic_t: 保证被内核信号打断时，读写这个变量是不可分割的原子操作。
volatile std::sig_atomic_t stop_requested = 0;

enum class SessionResult {
    Stop,         // 收到 Ctrl+C (SIGINT/SIGTERM)
    Disconnected, // 串口断开或读写出错 -> 外层去重连
    FatalError    // CSV 写失败 -> 程序退出
};

// [内核信号机制] 按下 Ctrl+C 时，终端驱动识别 0x03，内核给本进程打上 SIGINT 标记。
// 在进程从内核态（例如 poll 休眠）返回用户态的瞬间，内核跳转执行本函数。
void request_stop(int)
{
    stop_requested = 1;
}

// 借用 poll 超时休眠 1000ms，不占 CPU；且等待期间若收到 SIGINT 会立刻被内核打断唤醒秒退。
void wait_before_retry(int timeout_ms)
{
    poll(nullptr, 0, timeout_ms);
}

bool send_command_line(const std::string& cmd_line, int fd, std::uint8_t& sequence)
{
    std::istringstream iss(cmd_line);
    std::string op;
    if (!(iss >> op)) {
        return true;
    }

    if (op == "0" || op == "1") {
        std::uint8_t frame[PROTO_LEN_ENABLE];
        pack_enable(sequence++, op == "1" ? 1u : 0u, frame);
        if (serial_write_all(fd, frame, sizeof(frame)) < 0) {
            std::perror("write enable");
            return false;
        }
        return true;
    }

    if (op == "c") {
        std::uint8_t frame[PROTO_LEN_CLEAR_FAULT];
        pack_clear_fault(sequence++, frame);
        if (serial_write_all(fd, frame, sizeof(frame)) < 0) {
            std::perror("write clear_fault");
            return false;
        }
        return true;
    }

    if (op == "t") {
        unsigned int mode = 0;
        std::int32_t target = 0;
        std::string extra;
        if (!(iss >> mode >> target) || (iss >> extra) || mode > CTRL_MODE_VELOCITY) {
            std::cerr << "usage: t <mode:0|1|2> <target>\n";
            return true;
        }
        std::uint8_t frame[PROTO_LEN_TARGET];
        pack_target(sequence++, static_cast<std::uint8_t>(mode), target, frame);
        if (serial_write_all(fd, frame, sizeof(frame)) < 0) {
            std::perror("write target");
            return false;
        }
        return true;
    }

    std::cerr << "unknown cmd (use: 1, 0, c, t <mode> <target>)\n";
    return true;
}

bool handle_keyboard(struct pollfd& keyboard, std::string& kb_line,
                     int fd, std::uint8_t& sequence)
{
    if (keyboard.revents & (POLLERR | POLLNVAL)) {
        keyboard.fd = -1;
        return true;
    }
    if ((keyboard.revents & (POLLIN | POLLHUP)) == 0) {
        return true;
    }

    char buf[64];
    const ssize_t n = read(keyboard.fd, buf, sizeof(buf));
    if (n == 0) {
        keyboard.fd = -1;
        return true;
    }
    if (n < 0) {
        if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
            std::perror("read keyboard");
            keyboard.fd = -1;
        }
        return true;
    }

    for (ssize_t i = 0; i < n; ++i) {
        if (buf[i] == '\r') {
            continue;
        }
        if (buf[i] == '\n') {
            const bool ok = send_command_line(kb_line, fd, sequence);
            kb_line.clear();
            if (!ok) {
                return false;
            }
        } else if (kb_line.size() < 64) {
            kb_line.push_back(buf[i]);
        }
    }
    return true;
}

SessionResult run_session(int fd, std::ofstream& csv, TcpServer& tcp,
                          Clock::time_point start, std::uint8_t& sequence)
{
    constexpr auto heartbeat_period = Milliseconds(100);
    constexpr auto status_timeout = Milliseconds(500);
    // [时钟源] steady_clock 底层调用 clock_gettime(CLOCK_MONOTONIC)（单调递增，不受校时跳变影响）。
    const auto session_start = Clock::now();
    auto next_heartbeat = session_start;
    int kb_fd = STDIN_FILENO;
    LineReceiver rx;
    std::string kb_line;
    StatusMonitor monitor(session_start, status_timeout);

    while (!stop_requested) {
        const auto now = Clock::now();
        monitor.check(now);

        if (now >= next_heartbeat) {
            // [本进程栈内存] 8 字节心跳帧，经 serial_write_all 送入内核 TTY 驱动 -> USB -> TX 引脚。
            std::uint8_t frame[PROTO_LEN_HB];
            pack_heartbeat(sequence++, frame);
            if (serial_write_all(fd, frame, sizeof(frame)) < 0) {
                std::perror("write heartbeat");
                return SessionResult::Disconnected;
            }
            next_heartbeat = now + heartbeat_period;
        }

        // [统一 I/O 多路复用] 把串口(0)、键盘(1)、TCP 监听与已连接客户端(2..)全部放进一次 poll()
        std::vector<struct pollfd> pfds;
        pfds.reserve(8);
        pfds.push_back({fd, POLLIN, 0});
        pfds.push_back({kb_fd, POLLIN, 0});
        const std::size_t tcp_start_idx = pfds.size();
        tcp.append_pollfds(pfds);

        const auto remaining = next_heartbeat - Clock::now();
        const auto timeout = remaining > Clock::duration::zero()
            ? std::chrono::ceil<Milliseconds>(remaining).count() : 0;
        // [用户态 -> 内核态 -> 任务调度器]
        // 进程在这里挂入等待队列，状态由 R(Running) 转为 S(TASK_INTERRUPTIBLE 休眠) 并让出 CPU。
        // 串口数据、键盘输入、TCP 连接/指令或 100ms 定时器到期时由内核唤醒。
        const int ready = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), static_cast<int>(timeout));
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("poll");
            return SessionResult::Disconnected;
        }
        if (stop_requested || ready == 0) {
            continue;
        }
        if (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            std::cerr << "serial disconnected or invalid\n";
            return SessionResult::Disconnected;
        }
        if (pfds[0].revents & POLLIN) {
            // [栈内存 buf] read() 穿越内核态，把内核 TTY 接收环形缓冲里的字节拷贝到本函数栈上。
            char buf[64];
            const ssize_t n = read(fd, buf, sizeof(buf));
            if (n > 0) {
                const auto rx_now = Clock::now();
                const auto host_ms = std::chrono::duration_cast<Milliseconds>(
                    rx_now - start).count();
                if (!consume_bytes(rx, buf, static_cast<std::size_t>(n),
                                   csv, host_ms, monitor, rx_now,
                                   [&tcp](const std::string& line) {
                                       tcp.broadcast_line(line);
                                   })) {
                    return SessionResult::FatalError;
                }
            } else if (n == 0) {
                std::cerr << "serial closed\n";
                return SessionResult::Disconnected;
            } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                std::perror("read serial");
                return SessionResult::Disconnected;
            }
        }
        if (!handle_keyboard(pfds[1], kb_line, fd, sequence)) {
            return SessionResult::Disconnected;
        }
        kb_fd = pfds[1].fd; // 若 stdin 已关闭/失效，同步置为 -1 不再监听

        // 处理远程 TCP 客户端连入与遥控命令（与本地键盘共用 send_command_line）
        if (!tcp.handle_events(pfds, tcp_start_idx,
                               [fd, &sequence](const std::string& cmd) {
                                   return send_command_line(cmd, fd, sequence);
                               })) {
            return SessionResult::Disconnected;
        }
    }
    return SessionResult::Stop;
}

} // namespace

int main(int argc, char* argv[])
{
    if (argc < 3 || argc > 4) {
        std::cerr << "Usage: " << argv[0] << " <serial_port> <csv_path> [tcp_port]\n";
        return 1;
    }

    std::uint16_t tcp_port = 9000;
    if (argc == 4) {
        const std::string_view port_sv(argv[3]);
        const auto res = std::from_chars(port_sv.data(), port_sv.data() + port_sv.size(), tcp_port);
        if (res.ec != std::errc{} || res.ptr != port_sv.data() + port_sv.size()) {
            std::cerr << "Invalid tcp_port: " << argv[3] << '\n';
            return 1;
        }
    }

    if (std::signal(SIGINT, request_stop) == SIG_ERR ||
        std::signal(SIGTERM, request_stop) == SIG_ERR ||
        std::signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        std::perror("signal");
        return 1;
    }

    TcpServer tcp;
    if (!tcp.start(tcp_port)) {
        return 1;
    }

    std::ofstream csv(argv[2], std::ios::app);
    if (!csv) {
        std::cerr << "cannot open CSV: " << argv[2] << '\n';
        return 1;
    }
    csv.seekp(0, std::ios::end);
    if (csv.tellp() == std::streampos(0)) {
        csv << "host_ms,t,st,m,tgt,pos,vel,d,f,s\n";
        csv.flush();
    }
    if (!csv) {
        std::cerr << "cannot initialize CSV: " << argv[2] << '\n';
        return 1;
    }

    const auto start = Clock::now();
    std::uint8_t sequence = 0;
    bool waiting_logged = false;

    while (!stop_requested) {
        const int fd = serial_open(argv[1]);
        if (fd < 0) {
            if (!waiting_logged) {
                std::cerr << "waiting for serial port: " << argv[1] << '\n';
                waiting_logged = true;
            }
            wait_before_retry(1000);
            continue;
        }

        waiting_logged = false;
        std::cout << "serial connected: " << argv[1] << std::endl;
        const SessionResult res = run_session(fd, csv, tcp, start, sequence);
        // [释放内核资源] 断开或退出前必须 close(fd)，否则会泄漏本进程文件描述符表项与内核引用。
        // （对比 csv: std::ofstream 靠 RAII 在离开 main 作用域时自动析构关闭。）
        close(fd);

        if (res == SessionResult::Stop) {
            return 0;
        }
        if (res == SessionResult::FatalError) {
            return 1;
        }
        std::cerr << "serial disconnected, retrying...\n";
        wait_before_retry(1000);
    }

    return 0;
}
