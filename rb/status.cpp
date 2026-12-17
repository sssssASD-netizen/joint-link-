#include "status.hpp"

#include <charconv>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string_view>
#include <system_error>

StatusMonitor::StatusMonitor(Clock::time_point start_time, Milliseconds timeout_ms)
    : last_status_time(start_time), timeout(timeout_ms)
{
}

void StatusMonitor::on_valid_status(Clock::time_point now)
{
    last_status_time = now;
    if (timed_out) {
        timed_out = false;
        std::cout << "status recovered" << std::endl;
    }
}

void StatusMonitor::check(Clock::time_point now)
{
    if (!timed_out && (now - last_status_time >= timeout)) {
        timed_out = true;
        std::cerr << "status timeout" << std::endl;
    }
}

namespace {

template <typename T>
bool parse_field(std::string_view token, std::string_view prefix,
                 T& value, int base = 10)
{
    if (token.substr(0, prefix.size()) != prefix || token.size() == prefix.size()) {
        return false;
    }
    token.remove_prefix(prefix.size());
    const char* end = token.data() + token.size();
    const auto result = std::from_chars(token.data(), end, value, base);
    return result.ec == std::errc{} && result.ptr == end;
}

bool is_valid_state(const std::string& state)
{
    return state == "INIT" || state == "SAFE" || state == "RUN" || state == "FAULT";
}

bool log_line(std::ofstream& csv, const std::string& line,
              Milliseconds::rep host_ms, StatusMonitor& monitor,
              Clock::time_point now)
{
    Status status;
    if (!parse_status(line, status)) {
        return true;
    }

    monitor.on_valid_status(now);

    csv << host_ms << ',' << status.tick << ',' << status.state << ','
        << status.mode << ',' << status.target << ',' << status.pos << ','
        << status.vel << ',' << status.duty << ",0x"
        << std::hex << std::uppercase << std::setw(4) << std::setfill('0')
        << status.fault << std::dec << ',' << status.skips << '\n';
    csv.flush();
    if (!csv) {
        std::cerr << "cannot write CSV\n";
        return false;
    }
    std::cout << "status: " << line << std::endl;
    return true;
}

} // namespace

bool parse_status(const std::string& line, Status& status)
{
    std::istringstream input(line);
    std::string tick, st, mode, tgt, pos, vel, duty, fault, skips, extra;
    if (!(input >> tick >> st >> mode >> tgt >> pos >> vel >> duty >> fault >> skips)
        || (input >> extra)) {
        return false;
    }
    if (!st.rfind("st=", 0) == 0) {
        return false;
    }
    status.state = st.substr(3);

    return parse_field(tick, "t=", status.tick)
        && is_valid_state(status.state)
        && parse_field(mode, "m=", status.mode) && status.mode <= 2
        && parse_field(tgt, "tgt=", status.target)
        && parse_field(pos, "pos=", status.pos)
        && parse_field(vel, "vel=", status.vel)
        && parse_field(duty, "d=", status.duty)
        && status.duty >= -999 && status.duty <= 999
        && parse_field(fault, "f=0x", status.fault, 16)
        && parse_field(skips, "s=", status.skips);
}

bool consume_bytes(LineReceiver& rx, const char* data, std::size_t size,
                   std::ofstream& csv, Milliseconds::rep host_ms,
                   StatusMonitor& monitor, Clock::time_point now)
{
    constexpr std::size_t max_line_size = 128;

    for (std::size_t i = 0; i < size; ++i) {
        const char c = data[i];
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            if (!rx.dropping && !rx.line.empty()
                && !log_line(csv, rx.line, host_ms, monitor, now)) {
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
