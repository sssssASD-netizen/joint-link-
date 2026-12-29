#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <string>

using Clock = std::chrono::steady_clock;
using Milliseconds = std::chrono::milliseconds;

struct Status {
    std::uint32_t tick{};
    std::string state;       // INIT / SAFE / RUN / FAULT
    std::uint32_t mode{};    // 0=OPEN_LOOP, 1=POSITION, 2=VELOCITY
    std::int32_t target{};
    std::int32_t pos{};      // 0.01 deg
    std::int32_t vel{};      // 0.01 deg/s
    std::int32_t duty{};     // -999..+999
    std::uint16_t fault{};   // fault_mask bitmask
    std::uint32_t skips{};
};

// 状态新鲜度与超时监控
struct StatusMonitor {
    Clock::time_point last_status_time;
    Milliseconds timeout;
    bool timed_out = false;

    StatusMonitor(Clock::time_point start_time, Milliseconds timeout_ms);
    void on_valid_status(Clock::time_point now);
    void check(Clock::time_point now);
};

// 串口字节流按行拼接缓冲
struct LineReceiver {
    std::string line;
    bool dropping = false;
};

// 解析一行 v1.0 文本状态，返回是否格式合法
bool parse_status(const std::string& line, Status& status);

// 消费串口读到的字节流，拼行后解析、写 CSV 并刷新状态监控（可选回调转发给 TCP 广播）
bool consume_bytes(LineReceiver& rx, const char* data, std::size_t size,
                   std::ofstream& csv, Milliseconds::rep host_ms,
                   StatusMonitor& monitor, Clock::time_point now,
                   const std::function<void(const std::string&)>& on_valid_line = nullptr);
