#include "serial.hpp"
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <poll.h>

int serial_open(const char *path) {
  // [用户态 -> 内核 VFS -> TTY 核心 -> ch341 USB 转串口驱动]
  // /dev/ttyUSB0 不是磁盘上的普通文件，而是内核为 USB-TTL 芯片创建的字符设备节点。
  // open() 返回的 fd 是本进程“打开文件表”里的整数下标（指向内核 struct file）。
  // O_NOCTTY: 不把串口当控制终端（防止线上数据误发信号杀掉本进程）；
  // O_NONBLOCK: 读写时不让进程在驱动层死等，配合上层 poll() 调度。
  int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK);
  if (fd < 0) {
    std::perror("Please open serial port first");
    return -1;
  }

  // [仅本进程栈内存] tio 只是当前函数栈里的一个局部变量，此时还没碰内核和硬件。
  struct termios tio{};
  // [系统调用 ioctl(TCGETS)] 从内核 TTY 驱动把当前串口配置拷贝到栈上的 tio。
  if (tcgetattr(fd, &tio) < 0) {
    std::perror("Please get serial port attributes first");
    close(fd);
    return -1;
  }

  // 关闭行缓冲/回显/换行转换，确保 0xAA 0x55 等二进制字节原样直通硬件 TX/RX 引脚。
  cfmakeraw(&tio);

  // 只修改栈变量 tio 里的波特率字段（115200 bps ≈ 每秒最多 11520 字节，1 字节约 86.8us）。
  if (cfsetispeed(&tio, B115200) < 0 || cfsetospeed(&tio, B115200) < 0) {
    std::perror("Please set serial port speed first");
    close(fd);
    return -1;
  }
  tio.c_cflag |= (CLOCAL | CREAD);        // 忽略载波检测(DCD)，启用硬件接收器
  tio.c_cflag &= ~(CSTOPB | CRTSCTS);     // 1 停止位；禁用 RTS/CTS 硬件流控（我们只接了 TX/RX/GND）
  tio.c_iflag &= ~(IXON | IXOFF | IXANY); // 禁用软件流控（防止二进制帧里的 0x11/0x13 被内核吞掉）

  // [关键一步: 系统调用 ioctl(TCSETS)] 真正穿越用户态/内核态边界，
  // 通知 ch341 驱动通过 USB 控制传输改写 CH340 芯片内部的波特率分频器与线控寄存器。
  if(tcsetattr(fd, TCSANOW, &tio) < 0) {
    std::perror("Please set serial port attributes first");
    close(fd);
    return -1;
  }
  // 清空内核 TTY 驱动里的收发环形缓冲，丢掉打开串口前残留的毛刺/旧数据。
  tcflush(fd, TCIOFLUSH);

  return fd;
}

int serial_write_all(int fd, const void* buf, size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(buf);
    std::size_t offset = 0;

    while (offset < size) {
        // [用户态 -> 内核态 write 系统调用]
        // 注意：write() 返回成功只是把字节拷贝进了“内核 TTY 发送缓冲区”，并不是等 TX 引脚发完。
        // 随后内核通过 USB 总线(URB)发给 CH340，CH340 再按 115200 波特率拉高/拉低 TX 引脚电平。
        ssize_t n = write(fd, bytes + offset, size - offset);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            // 系统调用在内核中被信号（如 SIGINT）打断，重新尝试
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // 非阻塞模式下，内核发送缓冲区暂时满了：
            // 用 poll(POLLOUT) 让进程主动休眠让出 CPU（进入 TASK_INTERRUPTIBLE），
            // 等硬件把缓冲腾空、内核唤醒本进程后再继续写，避免忙等把 CPU 跑满 100%。
            struct pollfd pfd{fd, POLLOUT, 0};
            int ready = poll(&pfd, 1, 100); // 最多等 100ms 变为可写
            if (ready > 0 && (pfd.revents & POLLOUT)) {
                continue;
            }
            if (ready < 0 && errno == EINTR) {
                continue;
            }
            if (ready == 0) {
                errno = ETIMEDOUT;
            }
            return -1;
        } else {
            if (n == 0) {
                errno = EIO;
            }
            return -1;
        }
    }
    return 0;
}