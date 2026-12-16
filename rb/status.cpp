#include "status.hpp"

#include <charconv>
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

bool log_line(std::ofstream& csv, const std::string& line,
              Milliseconds::rep host_ms, StatusMonitor& monitor,
              Clock::time_point now)
{
    Status status;
    if (!parse_status(line, status)) {
        return true;
    }

    monitor.on_valid_status(now);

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

} // namespace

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
