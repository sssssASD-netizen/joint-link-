#pragma once 
#include <chrono>
#include <cstdint>
#include <string>
#include <cstddef>

using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;

struct Status {
    std::uint32_t tick{};
    std::uint32_t adc{};
    std::uint32_t duty{};
    std::string mode;
    std::uint32_t comm_ok{};
    std::uint32_t skips{};
    std::uint32_t host_enable{};

};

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


// 解析状态行，返回是否成功解析
bool parse_status(const std::string& line, Status& status);

struct StatusMonitor {
    Clock::time_point last_status_time;
    Milliseconds timeout;
    bool time_out = false;

    StatusMonitor(Clock::time_point start_time, Milliseconds timeout_ms);
    void on_valid_status(Clock::time_point now);
    void check(Clokc::time_point now);
};

struct LineReceiver {
    std::string line;
    bool dropping = false;

    template <typename Callback>
    bool feed(const char* data, std::size_t size, Callback&& on_line);
};
