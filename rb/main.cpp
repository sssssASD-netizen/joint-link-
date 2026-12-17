#include "serial.hpp"
#include "status.hpp"
#include "proto.h"

#include <cerrno>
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
#include <unistd.h>

namespace {

volatile std::sig_atomic_t stop_requested = 0;

enum class SessionResult {
    Stop,         // 收到 Ctrl+C (SIGINT/SIGTERM)
    Disconnected, // 串口断开或读写出错 -> 外层去重连
    FatalError    // CSV 写失败 -> 程序退出
};

void request_stop(int)
{
    stop_requested = 1;
}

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

SessionResult run_session(int fd, std::ofstream& csv,
                          Clock::time_point start, std::uint8_t& sequence)
{
    constexpr auto heartbeat_period = Milliseconds(100);
    constexpr auto status_timeout = Milliseconds(500);
    const auto session_start = Clock::now();
    auto next_heartbeat = session_start;
    struct pollfd pfd[2] = {{fd, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}};
    LineReceiver rx;
    std::string kb_line;
    StatusMonitor monitor(session_start, status_timeout);

    while (!stop_requested) {
        const auto now = Clock::now();
        monitor.check(now);

        if (now >= next_heartbeat) {
            std::uint8_t frame[PROTO_LEN_HB];
            pack_heartbeat(sequence++, frame);
            if (serial_write_all(fd, frame, sizeof(frame)) < 0) {
                std::perror("write heartbeat");
                return SessionResult::Disconnected;
            }
            next_heartbeat = now + heartbeat_period;
        }

        const auto remaining = next_heartbeat - Clock::now();
        const auto timeout = remaining > Clock::duration::zero()
            ? std::chrono::ceil<Milliseconds>(remaining).count() : 0;
        const int ready = poll(pfd, 2, static_cast<int>(timeout));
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
        if (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            std::cerr << "serial disconnected or invalid\n";
            return SessionResult::Disconnected;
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
        if (!handle_keyboard(pfd[1], kb_line, fd, sequence)) {
            return SessionResult::Disconnected;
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
    if (std::signal(SIGINT, request_stop) == SIG_ERR ||
        std::signal(SIGTERM, request_stop) == SIG_ERR) {
        std::perror("signal");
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
        const SessionResult res = run_session(fd, csv, start, sequence);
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
