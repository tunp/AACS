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

using namespace std;

int getSocketFd(string socketName) {
  int fd;
  if ((fd = socket(PF_UNIX, SOCK_SEQPACKET, 0)) < 0)
    throw runtime_error("socket failed");
  struct sockaddr_un addr;
  memset(&addr, 0, sizeof(addr));
  addr.sun_family = AF_UNIX;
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

  ioctl(fd, UI_SET_EVBIT, EV_ABS);
  ioctl(fd, UI_SET_EVBIT, EV_KEY);
  ioctl(fd, UI_SET_ABSBIT, ABS_MT_POSITION_X);
  ioctl(fd, UI_SET_ABSBIT, ABS_MT_POSITION_Y);
  ioctl(fd, UI_SET_ABSBIT, ABS_MT_TRACKING_ID);
  ioctl(fd, UI_SET_ABSBIT, ABS_MT_TOUCH_MAJOR);
  ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH);

  struct uinput_setup us;
  memset(&us, 0, sizeof(us));
  us.id.bustype = BUS_USB;
  us.id.vendor = 0x18d1;
  us.id.product = 0x2d00;
  strcpy(us.name, "AAServer Virtual Touchscreen");
  ioctl(fd, UI_DEV_SETUP, &us);
  ioctl(fd, UI_DEV_CREATE);

  struct uinput_abs_setup abs_x;
  memset(&abs_x, 0, sizeof(abs_x));
  abs_x.code = ABS_MT_POSITION_X;
  abs_x.absinfo.maximum = width - 1;
  ioctl(fd, UI_ABS_SETUP, &abs_x);

  struct uinput_abs_setup abs_y;
  memset(&abs_y, 0, sizeof(abs_y));
  abs_y.code = ABS_MT_POSITION_Y;
  abs_y.absinfo.maximum = height - 1;
  ioctl(fd, UI_ABS_SETUP, &abs_y);

  struct uinput_abs_setup abs_tid;
  memset(&abs_tid, 0, sizeof(abs_tid));
  abs_tid.code = ABS_MT_TRACKING_ID;
  abs_tid.absinfo.minimum = -1;
  abs_tid.absinfo.maximum = 65535;
  ioctl(fd, UI_ABS_SETUP, &abs_tid);

  struct uinput_abs_setup abs_major;
  memset(&abs_major, 0, sizeof(abs_major));
  abs_major.code = ABS_MT_TOUCH_MAJOR;
  abs_major.absinfo.maximum = 255;
  ioctl(fd, UI_ABS_SETUP, &abs_major);

  cout << "uinput device created: " << width << "x" << height << endl;
  return fd;
}

tuple<uint32_t, uint32_t> getScreenConfig(int fd) {
  sendMessage(fd, (const uint8_t *)"\x02\x00\x00", 3);
  auto resp = recvMessage(fd);

  tag::aas::ServiceDiscoveryResponse sdr;
  sdr.ParseFromArray(resp.data(), resp.size());
  for (auto &ch : sdr.channels()) {
    if (ch.has_input_channel() && ch.input_channel().has_screen_config()) {
      auto &sc = ch.input_channel().screen_config();
      cout << "screen_config: " << sc.width() << "x" << sc.height() << endl;
      return make_tuple(sc.width(), sc.height());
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
    cout << "Usage: GetEvents <socket> [screen_width screen_height]" << endl;
    cout << "  If width/height not specified, parsed from service descriptor"
         << endl;
    exit(1);
  }

  auto sockFd = getSocketFd(argv[1]);

  uint32_t width, height;
  if (argc >= 4) {
    width = stoi(argv[2]);
    height = stoi(argv[3]);
    cout << "screen_config: " << width << "x" << height << " (manual)" << endl;
  } else {
    tie(width, height) = getScreenConfig(sockFd);
  }

  openInputChannel(sockFd);

  int ufd = setupUinput(width, height);

  set<int32_t> activeSlots;
  const auto maxBufSize = 2048;
  uint8_t buffer[maxBufSize];

  while (true) {
    auto realSize = read(sockFd, buffer, maxBufSize);
    if (realSize <= 0)
      throw runtime_error("socket read failed");

    tag::aas::InputEvent ie;
    ie.ParseFromArray(buffer + 4, realSize - 4);

    if (!ie.has_touch_event())
      continue;

    auto &te = ie.touch_event();
    auto action = te.touch_action();

    for (auto &tl : te.touch_location()) {
      int32_t pid = tl.pid();
      switch (action) {
      case tag::aas::Press:
      case tag::aas::Down:
        emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, pid);
        emit(ufd, EV_ABS, ABS_MT_POSITION_X, tl.x());
        emit(ufd, EV_ABS, ABS_MT_POSITION_Y, tl.y());
        emit(ufd, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
        if (activeSlots.empty())
          emit(ufd, EV_KEY, BTN_TOUCH, 1);
        activeSlots.insert(pid);
        break;
      case tag::aas::Drag:
        emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, pid);
        emit(ufd, EV_ABS, ABS_MT_POSITION_X, tl.x());
        emit(ufd, EV_ABS, ABS_MT_POSITION_Y, tl.y());
        break;
      case tag::aas::Release:
      case tag::aas::Up:
        emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, -1);
        activeSlots.erase(pid);
        if (activeSlots.empty())
          emit(ufd, EV_KEY, BTN_TOUCH, 0);
        break;
      }
    }
    emit(ufd, EV_SYN, SYN_REPORT, 0);
  }

  ioctl(ufd, UI_DEV_DESTROY);
  close(ufd);
  close(sockFd);
  return 0;
}
