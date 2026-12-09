#include "serial.hpp"
#include <cstdio>
#include <fcntl.h>
#include <termios.h>
#include <unistd.h>

int serial_open(const char *path) {
  int fd = open(path, O_RDWR | O_NOCTTY | O_NDELAY);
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

  cfmakeraw(&tio);
  if(cfsetispeed(&tio,B115200) < 0 || cfsetospeed(&tio,B115200) <0{
    std::perror("Please set serial port speed first");
    close(fd);
    return -1;
  }
  return fd;
}
