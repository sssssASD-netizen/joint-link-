#include "serial.hpp"
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>
#include <poll.h>

int serial_open(const char *path) {
  int fd = open(path, O_RDWR | O_NOCTTY | O_NONBLOCK); // 打开串口设备文件，O_RDWR表示可读写，O_NOCTTY表示不成为控制终端，O_NONBLOCK表示非阻塞模式
  if (fd < 0) {
    std::perror("Please open serial port first");
    return -1;
  }

  struct termios tio{};
  if (tcgetattr(fd, &tio) < 0) {
    std::perror("Please get serial port attributes first");
    close(fd);
    return -1;
  }

  cfmakeraw(&tio); // 设置终端为原始模式，禁用输入和输出的处理功能，使数据以原始字节流的形式传输
  
    
  if (cfsetispeed(&tio, B115200) < 0 || cfsetospeed(&tio, B115200) < 0) {
    std::perror("Please set serial port speed first");
    close(fd);
    return -1;
  }
  tio.c_cflag |= (CLOCAL | CREAD);        // 设置本地连接和启用接收器
  tio.c_cflag &= ~(CSTOPB | CRTSCTS);     // 设置为1个停止位，禁用硬件流控制
  tio.c_iflag &= ~(IXON | IXOFF | IXANY); // 禁用软件流控制
  if(tcsetattr(fd, TCSANOW, &tio) < 0) { // 设置终端属性，TCSANOW表示立即生效
    std::perror("Please set serial port attributes first");
    close(fd);
    return -1;
  }
  tcflush(fd, TCIOFLUSH); // 刷新输入输出缓冲区，丢弃未处理的数据

  

  return fd;
}

int serial_write_all(int fd, const void* buf, size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(buf);
    std::size_t offset = 0;

    while (offset < size) {
        ssize_t n = write(fd, bytes + offset, size - offset);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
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