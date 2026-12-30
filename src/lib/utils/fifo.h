// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <stdint.h>
#include <string>

namespace ebusd {
// Nur für --dumpfile=fifo-v1:/... . Der Bus wartet niemals auf einen Leser.
// Vor jedem Byte steht 0x7d, am Anfang und nach einer Lücke 0x7e. Dort muss
// der Leser neu ansetzen. Nur ein Leser je FIFO, sie muss bereits bestehen.
class DumpFifo {
  int fd = -1;
  bool gap = true;
  time_t checked = -1;

 public:
  ~DumpFifo() { reset(); }
  void reset() {
    if (fd >= 0) ::close(fd);
    fd = -1;
    gap = true;
    checked = -1;
  }

  void send(const char* path, const unsigned char* data, size_t count) {
    struct timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
      gap = true;
      return;
    }
    if (checked != now.tv_sec) {
      // Nach Neuerstellung des Sockets zum neuen Inode wechseln.
      struct stat named{}, opened{};
      if (lstat(path, &named) != 0 || !S_ISFIFO(named.st_mode)) {
        reset();
      } else if (fd < 0 || fstat(fd, &opened) != 0 ||
                 named.st_dev != opened.st_dev || named.st_ino != opened.st_ino) {
        reset();
        // O_RDWR hält unter Linux eine Leseseite offen, auch ohne systemd.
        fd = ::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd >= 0 && (fstat(fd, &opened) != 0 || !S_ISFIFO(opened.st_mode))) reset();
      }
      checked = now.tv_sec;
    }
    if (fd < 0) return;
    while (count) {
      // Unter PIPE_BUF ist jeder Schreibvorgang atomar, auch bei EAGAIN.
      unsigned char packet[512];
      size_t n = count > 256 ? 256 : count;
      for (size_t i = 0; i < n; ++i) {
        packet[2*i] = gap && i == 0 ? 0x7e : 0x7d;
        packet[2*i+1] = data[i];
      }
      if (::write(fd, packet, 2*n) != static_cast<ssize_t>(2*n)) {
        gap = true;
        return;
      }
      gap = false;
      data += n;
      count -= n;
    }
  }
};
}  // namespace ebusd
