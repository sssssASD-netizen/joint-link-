#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <iostream>
#include <poll.h>
#include <string>
#include <termios.h>
#include <unistd.h>

int main(int argc, char *argv[]) {

  if (argc < 2) {
    std::cerr << "Usage:" << argv[0] << " <serial_port>\n";
    return 1;
  }
  std::cout << "Serial port:" << argv[1] << '\n';
  /*
  O_RDWR：允许读取和写入。
  O_NOCTTY：避免把这个串口作为进程的控制终端。
  O_NONBLOCK：使用非阻塞模式，后续配合 poll() 组织读写。
  */
  int fd = serial_open(argv[1]);
  if (fd < 0) {
    return 1;
  }

  if (tcsetattr(fd, TCSANOW, &tio) < 0) {
    std::perror("Error setting terminal attributes");
    close(fd);
    return 1;
  }
  std::cout << "Serial configured: 1152008N1, no flow control\n";

  constexpr char pin[] = "PING/n";
  constexpr ssize_t ping_len = sizeof(pin) - 1;
  cosnt ssize_t sent = write(fd, pin, ping_len);
  if(sent <0){
    std::perror("Error writing to serial port");
    close(fd);
    return 1;
  }

  std::string line;

  for (int round = 0; round < 5; ++round) {
    std::cout << "Round " << round + 1 << '\n';

    struct pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    int ready = poll(&pfd, 1, 5000); // 5秒超时
    if (ready < 0) {
      std::perror("Error during poll");
      close(fd);
      return 1;
    } else if (ready == 0) {
      std::cout << "Poll timeout, no data available\n";
      close(fd);
      return 0;
    } else {
      if ((pfd.revents & POLLIN) == 0) {
        std::cerr << "Unexpected poll event: " << pfd.revents << '\n';
        close(fd);
        return 1;
      }

      char buf[64];
      ssize_t n = read(fd, buf, sizeof(buf));

      if (n > 0) {
        for (ssize_t i = 0; i < n; i++) {
          char c = buf[i];
          if (c == '\r') {
            continue;
          }
          if (c == '\n') {
            std::cout << "line :" << line << '\n';
            line.clear();
          } else {
            if (line.size() >= 128) {
              std::cerr << "Line too long, discarding\n";
              close(fd);
              return 1;
            }
            line += c;
          }
        }
      } else if (n == 0) {
        std::cout << "No data received\n";
      } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
        std::cout << "No data available yet)\n";
      } else {
        std::perror("Error reading from serial port");
        close(fd);
        return 1;
      }
    }
  }
  close(fd);
  return 0;
}