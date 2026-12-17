#include "serial.hpp"
#include "status.hpp"
extern "C" {
#include "proto.h"
}

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <unistd.h>

namespace {

volatile std::sig_atomic_t stop_requested = 0;

enum class SessionResult {
    Stop, //CTRL+C
    Disconnect,//串口断开
    FatalErrot,//致命错误
};

void request_stop(int)
{
    stop_requested = 1;
}

void wait_before_retry(int timeout_ms)
{
    poll(nullptr, 0, timeout_ms);
    
}

bool handle_keyboard(struct pollfd& keyboard, int fd, std::uint8_t& sequence)
{
    if (keyboard.revents & (POLLERR | POLLNVAL)) {
        keyboard.fd = -1;
        return true;
    }
    if ((keyboard.revents & (POLLIN | POLLHUP)) == 0) {
        return true;
    }

    char key{};
    const ssize_t n = read(keyboard.fd, &key, 1);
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
    if (key != '0' && key != '1') {
        return true;
    }

    std::uint8_t frame[9];
    pack_cmd(sequence++, static_cast<std::uint8_t>(key - '0'), frame);
    if (serial_write_all(fd, frame, sizeof(frame)) < 0) {
        std::perror("write command");
        return false;
    }
    return true;
}

SessionResult run_session(int fd, std::ofstream& csv)
{
    constexpr auto heartbeat_period = Milliseconds(100);
    constexpr auto status_timeout = Milliseconds(500);
    const auto start = Clock::now();
    auto next_heartbeat = start;
    std::uint8_t sequence = 0;
    struct pollfd pfd[2] = {{fd, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}};
    LineReceiver rx;
    StatusMonitor monitor(start, status_timeout);

    while (!stop_requested) {
        const auto now = Clock::now();
        monitor.check(now);

        if (now >= next_heartbeat) {
            std::uint8_t frame[8];
            pack_heartbeat(sequence++, frame);
            if (serial_write_all(fd, frame, sizeof(frame)) < 0) {
                std::perror("write heartbeat");
                return SessionResult::Disconnect;
            }
            next_heartbeat = now + heartbeat_period;
        }

        const auto remaining = next_heartbeat - Clock::now();
        const auto timeout = remaining > Clock::duration::zero()
            ? std::chrono::ceil<Milliseconds>(remaining).count() : 0;
        const int ready = poll(pfd, 2, static_cast<int>(timeout));
        if (ready < 0) {
            // 系统调用被中断
            if (errno == EINTR) {
                continue;
            }
            std::perror("poll");
            return SessionResult::Disconnect;
        }
        if (stop_requested || ready == 0) {
            continue;
        }
        if (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            std::cerr << "serial disconnected or invalid\n";
            return SessionResult::FatalErrot;
        }
        if (pfd[0].revents & POLLIN) {
            char buf[64];
            const ssize_t n = read(fd, buf, sizeof(buf));
            if (n > 0) {
                const auto rx_now = Clock::now();
                const auto host_ms = std::chrono::duration_cast<Milliseconds>(
                    rx_now - start).count();
                if (!consume_bytes(rx, buf, static_cast<std::size_t>(n),
                                   csv, host_ms, monitor, rx_now)) {
                    return SessionResult::FatalErrot;
                }
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                std::perror("read serial");
                return SessionResult::Disconnect;
            }
        }
        if (!handle_keyboard(pfd[1], fd, sequence)) {
            return SessionResult::Disconnect;
        }
    }
    return SessionResult::Stop;
}

} // namespace

int main(int argc, char* argv[])
{
    if (argc != 3) {
        std::cerr << "Usage: " << argv[0] << " <serial_port> <csv_path>\n";
        return 1;
    }
    // 信号处理函数重定向到 request_stop，SIGINT 和 SIGTERM 触发时优雅退出
    if (std::signal(SIGINT, request_stop) == SIG_ERR ||
        std::signal(SIGTERM, request_stop) == SIG_ERR) {
        std::perror("signal");
        return 1;
    }

    const int fd = serial_open(argv[1]);
    if (fd < 0) {
        return 1;
    }

    // std::ios::app 追加模式，在文件末尾追加内容
    std::ofstream csv(argv[2], std::ios::app);
    if (!csv) {
        std::cerr << "cannot open CSV: " << argv[2] << '\n';
        close(fd);
        return 1;
    }
    // 定位到末尾以准确判断 CSV 文件原本是否为空
    csv.seekp(0, std::ios::end);
    if (csv.tellp() == std::streampos(0)) {
        csv << "host_ms,t,a,d,state,c,skips,host_enable\n";
        csv.flush();
    }
    if (!csv) {
        std::cerr << "cannot initialize CSV: " << argv[2] << '\n';
        close(fd);
        return 1;
    }
    const auto start = Clock::now();
    std::uint8_t sequence = 0;
    while (!stop_requested) {
        
        int fd = serial_open(argv[1]);
        if (fd < 0) {
            wait_before_retry(1000);
            continue;
        }

        SessionResult res = run_session(fd, csv);
        close(fd);
        if (res == SessionResult::Stop) {
            return 0;
        }
        if (res == SessionResult::FatalErrot) {
            return 1;
        }
        std::cerr << "serial disconnected, retrying...\n";
        wait_before_retry(1000);

    }

    
    close(fd);
    return status;
}
