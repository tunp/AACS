#include "Channel.pb.h"
#include "InputChannel.pb.h"
#include "InputEvent.pb.h"
#include "ServiceDiscoveryResponse.pb.h"
#include "TouchAction.pb.h"
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <linux/input.h>
#include <linux/uinput.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <set>
#include <map>

using namespace std;

int getSocketFd(string socketName) {
  int fd;
  if ((fd = socket(PF_UNIX, SOCK_SEQPACKET, 0)) < 0)
    throw runtime_error("socket failed");
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
  if (socketName.size() >= sizeof(addr.sun_path))
    throw runtime_error("socket path too long");
  strcpy(addr.sun_path, socketName.c_str());
  if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == -1)
    throw runtime_error("connect failed");
  return fd;
}

void sendMessage(int fd, const uint8_t *data, size_t len) {
  if (write(fd, data, len) != (ssize_t)len)
    throw runtime_error("write failed");
}

vector<uint8_t> recvMessage(int fd) {
  uint8_t buf[2048];
  auto n = read(fd, buf, sizeof(buf));
  if (n <= 0)
    throw runtime_error("read failed");
  return vector<uint8_t>(buf, buf + n);
}

void emit(int fd, int type, int code, int value) {
  struct input_event ev;
  memset(&ev, 0, sizeof(ev));
  ev.type = type;
  ev.code = code;
  ev.value = value;
  if (write(fd, &ev, sizeof(ev)) != sizeof(ev))
    throw runtime_error("uinput write failed");
}

int setupUinput(uint32_t width, uint32_t height) {
  int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
  if (fd < 0)
    throw runtime_error("open /dev/uinput failed (run as root)");

  if (ioctl(fd, UI_SET_EVBIT, EV_ABS) < 0)
    throw runtime_error("UI_SET_EVBIT EV_ABS failed");
  if (ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0)
    throw runtime_error("UI_SET_EVBIT EV_KEY failed");
  if (ioctl(fd, UI_SET_ABSBIT, ABS_MT_SLOT) < 0 ||
      ioctl(fd, UI_SET_ABSBIT, ABS_MT_POSITION_X) < 0 ||
      ioctl(fd, UI_SET_ABSBIT, ABS_MT_POSITION_Y) < 0 ||
      ioctl(fd, UI_SET_ABSBIT, ABS_MT_TRACKING_ID) < 0 ||
      ioctl(fd, UI_SET_ABSBIT, ABS_MT_TOUCH_MAJOR) < 0)
    throw runtime_error("UI_SET_ABSBIT failed");
  if (ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH) < 0)
    throw runtime_error("UI_SET_KEYBIT failed");

  struct uinput_user_dev uidev;
  memset(&uidev, 0, sizeof(uidev));
  strcpy(uidev.name, "AAServer Virtual Touchscreen");
  uidev.id.bustype = BUS_USB;
  uidev.id.vendor = 0x18d1;
  uidev.id.product = 0x2d00;
  uidev.absmin[ABS_MT_POSITION_X] = 0;
  uidev.absmax[ABS_MT_POSITION_X] = width - 1;
  uidev.absmin[ABS_MT_POSITION_Y] = 0;
  uidev.absmax[ABS_MT_POSITION_Y] = height - 1;
  uidev.absmin[ABS_MT_SLOT] = 0;
  uidev.absmax[ABS_MT_SLOT] = 9;
  uidev.absmin[ABS_MT_TRACKING_ID] = -1;
  uidev.absmax[ABS_MT_TRACKING_ID] = 65535;
  uidev.absmin[ABS_MT_TOUCH_MAJOR] = 0;
  uidev.absmax[ABS_MT_TOUCH_MAJOR] = 255;

  if (write(fd, &uidev, sizeof(uidev)) != sizeof(uidev))
    throw runtime_error("write uinput_user_dev failed");
  if (ioctl(fd, UI_DEV_CREATE) < 0)
    throw runtime_error("UI_DEV_CREATE failed");

  cout << "uinput device created: " << width << "x" << height << endl;
  return fd;
}

constexpr uint32_t kFallbackWidth = 1920;
constexpr uint32_t kFallbackHeight = 1080;

tuple<uint32_t, uint32_t> getScreenConfig(int fd) {
  sendMessage(fd, (const uint8_t *)"\x02\x00\x00", 3);
  auto resp = recvMessage(fd);

  tag::aas::ServiceDiscoveryResponse sdr;
  sdr.ParseFromArray(resp.data(), resp.size());
  for (auto &ch : sdr.channels()) {
    if (ch.has_input_channel() && ch.input_channel().has_screen_config()) {
      auto &sc = ch.input_channel().screen_config();
      uint32_t width = sc.width();
      uint32_t height = sc.height();
      cout << "screen_config: " << width << "x" << height << endl;
      if (width == 0 || height == 0) {
        width = kFallbackWidth;
        height = kFallbackHeight;
        cout << "  zero/invalid screen_config, falling back to " << width << "x"
             << height << endl;
      }
      return make_tuple(width, height);
    }
  }
  throw runtime_error("no input channel with screen_config found");
}

uint8_t openInputChannel(int fd) {
  uint8_t req[3] = {0, 1, 0};
  sendMessage(fd, req, 3);
  auto resp = recvMessage(fd);
  if (resp.size() != 1)
    throw runtime_error("unexpected response size for channel query");
  uint8_t channelId = resp[0];
  cout << "input channel: " << (int)channelId << endl;

  uint8_t rawReq[3] = {1, channelId, 0};
  sendMessage(fd, rawReq, 3);
  return channelId;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    cout << "Usage: GetEvents <socket> [--headunit WxH] [--display WxH]"
         << endl;
    cout << "  --headunit WxH  headunit touch coordinate space (for scaling)"
         << endl;
    cout << "  --display  WxH  wayland display resolution (uinput device size)"
         << endl;
    cout << "  If --headunit not specified, parsed from service descriptor"
         << endl;
    cout << "  If --display not specified, no scaling (uinput = headunit)"
         << endl;
    exit(1);
  }

  uint32_t headWidth = 0, headHeight = 0;
  uint32_t dispWidth = 0, dispHeight = 0;
  for (int i = 2; i < argc; i++) {
    if (string(argv[i]) == "--headunit" && i + 1 < argc) {
      if (sscanf(argv[i + 1], "%ux%u", &headWidth, &headHeight) != 2)
        throw runtime_error("invalid --headunit format, expected WxH");
      cout << "headunit: " << headWidth << "x" << headHeight << " (manual)"
           << endl;
      i++;
    } else if (string(argv[i]) == "--display" && i + 1 < argc) {
      if (sscanf(argv[i + 1], "%ux%u", &dispWidth, &dispHeight) != 2)
        throw runtime_error("invalid --display format, expected WxH");
      cout << "display: " << dispWidth << "x" << dispHeight << endl;
      i++;
    }
  }

  const auto maxBufSize = 2048;
  const int maxSlots = 10;

  while (true) {
    int sockFd;
    while (true) {
      try {
        sockFd = getSocketFd(argv[1]);
        break;
      } catch (const runtime_error &e) {
        cerr << "GetEvents: " << e.what() << ", retrying in 1s" << endl;
        sleep(1);
      }
    }

    int ufd = -1;
    try {
      uint32_t hw = headWidth, hh = headHeight;
      if (hw == 0 || hh == 0)
        tie(hw, hh) = getScreenConfig(sockFd);
      uint32_t dw = dispWidth ? dispWidth : hw;
      uint32_t dh = dispHeight ? dispHeight : hh;
      bool scaling = (dw != hw || dh != hh);
      if (scaling)
        cout << "scaling: " << hw << "x" << hh << " -> " << dw << "x" << dh
             << endl;

      openInputChannel(sockFd);
      ufd = setupUinput(dw, dh);

      int nextSlot = 0;
      set<int32_t> activeSlots;
      map<int32_t, int> pidToSlot;
      uint8_t buffer[maxBufSize];

      while (true) {
        auto realSize = read(sockFd, buffer, maxBufSize);
        if (realSize <= 0)
          throw runtime_error("socket read failed");
        if (realSize < 4)
          throw runtime_error("short frame from socket");

        tag::aas::InputEvent ie;
        ie.ParseFromArray(buffer + 4, realSize - 4);

        if (!ie.has_touch_event())
          continue;

        auto &te = ie.touch_event();
        auto action = te.touch_action();

        for (auto &tl : te.touch_location()) {
          int32_t pid = tl.pid();
          int32_t x = tl.x();
          int32_t y = tl.y();
          if (scaling) {
            x = (int32_t)((int64_t)x * dw / hw);
            y = (int32_t)((int64_t)y * dh / hh);
          }
          cout << "touch action=" << (int)action << " x=" << tl.x()
               << " y=" << tl.y() << " -> " << x << "," << y << " pid=" << pid
               << endl;
          switch (action) {
          case tag::aas::Press:
          case tag::aas::Down: {
            if (pidToSlot.find(pid) == pidToSlot.end()) {
              int slot = nextSlot;
              nextSlot = (nextSlot + 1) % maxSlots;
              pidToSlot[pid] = slot;
            }
            int slot = pidToSlot[pid];
            emit(ufd, EV_ABS, ABS_MT_SLOT, slot);
            emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, pid);
            emit(ufd, EV_ABS, ABS_MT_POSITION_X, x);
            emit(ufd, EV_ABS, ABS_MT_POSITION_Y, y);
            emit(ufd, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
            if (activeSlots.empty())
              emit(ufd, EV_KEY, BTN_TOUCH, 1);
            activeSlots.insert(pid);
            break;
          }
          case tag::aas::Drag: {
            if (pidToSlot.find(pid) == pidToSlot.end())
              break;
            int slot = pidToSlot[pid];
            emit(ufd, EV_ABS, ABS_MT_SLOT, slot);
            emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, pid);
            emit(ufd, EV_ABS, ABS_MT_POSITION_X, x);
            emit(ufd, EV_ABS, ABS_MT_POSITION_Y, y);
            break;
          }
          case tag::aas::Release:
          case tag::aas::Up: {
            if (pidToSlot.find(pid) == pidToSlot.end())
              break;
            int slot = pidToSlot[pid];
            emit(ufd, EV_ABS, ABS_MT_SLOT, slot);
            emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, -1);
            pidToSlot.erase(pid);
            activeSlots.erase(pid);
            if (activeSlots.empty())
              emit(ufd, EV_KEY, BTN_TOUCH, 0);
            break;
          }
          }
        }
        emit(ufd, EV_SYN, SYN_REPORT, 0);
      }
    } catch (const exception &e) {
      cerr << "GetEvents: " << e.what() << ", reconnecting" << endl;
      close(sockFd);
      if (ufd >= 0)
        close(ufd);
      sleep(1);
    }
  }
}
