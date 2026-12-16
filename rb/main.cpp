#include "serial.hpp"
extern "C" {
#include "proto.h"
}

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

namespace {

using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;

volatile std::sig_atomic_t stop_requested = 0;

void request_stop(int)
{
    stop_requested = 1;
}

struct Status {
    std::uint32_t tick{};
    std::uint32_t adc{};
    std::uint32_t duty{};
    std::string mode;
    std::uint32_t comm_ok{};
    std::uint32_t skips{};
    std::uint32_t host_enable{};
};

bool parse_field(std::string_view token, std::string_view prefix,
                 std::uint32_t& value)
{
    if (token.substr(0, prefix.size()) != prefix || token.size() == prefix.size()) {
        return false;
    }
    token.remove_prefix(prefix.size());
    const char* end = token.data() + token.size();
    const auto result = std::from_chars(token.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end;
}

bool parse_status(const std::string& line, Status& status)
{
    std::istringstream input(line);
    std::string tick, adc, duty, comm, skips, enabled, extra;
    if (!(input >> tick >> adc >> duty >> status.mode >> comm >> skips >> enabled)
        || (input >> extra)) {
        return false;
    }
    return parse_field(tick, "t=", status.tick)
        && parse_field(adc, "a=", status.adc)
        && parse_field(duty, "d=", status.duty)
        && (status.mode == "RUN" || status.mode == "SAFE")
        && parse_field(comm, "c=", status.comm_ok) && status.comm_ok <= 1
        && parse_field(skips, "s=", status.skips)
        && parse_field(enabled, "h=", status.host_enable) && status.host_enable <= 1;
}

bool log_line(std::ofstream& csv, const std::string& line, Milliseconds::rep host_ms)
{
    Status status;
    if (!parse_status(line, status)) {
        return true;
    }

    csv << host_ms << ',' << status.tick << ',' << status.adc << ','
        << status.duty << ',' << status.mode << ',' << status.comm_ok << ','
        << status.skips << ',' << status.host_enable << '\n';
    csv.flush();
    if (!csv) {
        std::cerr << "cannot write CSV\n";
        return false;
    }
    std::cout << "status: " << line << std::endl;
    return true;
}

struct LineReceiver {
    std::string line;
    bool dropping = false;
};

bool consume_bytes(LineReceiver& rx, const char* data, std::size_t size,
                   std::ofstream& csv, Milliseconds::rep host_ms)
{
    constexpr std::size_t max_line_size = 128;

    for (std::size_t i = 0; i < size; ++i) {
        const char c = data[i];
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            if (!rx.dropping && !rx.line.empty() && !log_line(csv, rx.line, host_ms)) {
                return false;
            }
            rx.line.clear();
            rx.dropping = false;
        } else if (!rx.dropping) {
            if (rx.line.size() < max_line_size) {
                rx.line.push_back(c);
            } else {
                std::cerr << "received line too long\n";
                rx.line.clear();
                rx.dropping = true;
            }
        }
    }
    return true;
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

int run_gateway(int fd, std::ofstream& csv)
{
    constexpr auto heartbeat_period = Milliseconds(100);
    const auto start = Clock::now();
    auto next_heartbeat = start;
    std::uint8_t sequence = 0;
    struct pollfd pfd[2] = {{fd, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}};
    LineReceiver rx;

    while (!stop_requested) {
        const auto now = Clock::now();
        if (now >= next_heartbeat) {
            std::uint8_t frame[8];
            pack_heartbeat(sequence++, frame);
            if (serial_write_all(fd, frame, sizeof(frame)) < 0) {
                std::perror("write heartbeat");
                return 1;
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
            return 1;
        }
        if (stop_requested || ready == 0) {
            continue;
        }
        if (pfd[0].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            std::cerr << "serial disconnected or invalid\n";
            return 1;
        }
        if (pfd[0].revents & POLLIN) {
            char buf[64];
            const ssize_t n = read(fd, buf, sizeof(buf));
            if (n > 0) {
                const auto host_ms = std::chrono::duration_cast<Milliseconds>(
                    Clock::now() - start).count();
                if (!consume_bytes(rx, buf, static_cast<std::size_t>(n), csv, host_ms)) {
                    return 1;
                }
            } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                std::perror("read serial");
                return 1;
            }
        }
        if (!handle_keyboard(pfd[1], fd, sequence)) {
            return 1;
        }
    }
    return 0;
}

} // namespace

int main(int argc, char* argv[])
{
    if (argc != 3) {
        std::cerr << "Usage: " << argv[0] << " <serial_port> <csv_path>\n";
        return 1;
    }
    //信号处理函数重定向到request_stop函数，SIGINT和SIGTERM信号触发时会调用该函数
    if (std::signal(SIGINT, request_stop) == SIG_ERR ||
        std::signal(SIGTERM, request_stop) == SIG_ERR) {
        std::perror("signal");
        return 1;
    }

    const int fd = serial_open(argv[1]);
    if (fd < 0) {
        return 1;
    }

    //std::ios::app追加模式，不新建文件而是在文件末尾追加内容
    std::ofstream csv(argv[2], std::ios::app);
    if (!csv) {
        std::cerr << "cannot open CSV: " << argv[2] << '\n';
        close(fd);
        return 1;
    }
    //为了配合 csv.tellp() 准确判断这个 CSV 文件原本是不是空的
    csv.seekp(0, std::ios::end);
    //检查 CSV 文件是否为空
    if (csv.tellp() == std::streampos(0)) {
        csv << "host_ms,t,a,d,state,c,skips,host_enable\n";
        csv.flush();
    }
    if (!csv) {
        std::cerr << "cannot initialize CSV: " << argv[2] << '\n';
        close(fd);
        return 1;
    }

    const int status = run_gateway(fd, csv);
    close(fd);
    return status;
}
