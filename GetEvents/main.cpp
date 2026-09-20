#include "Channel.pb.h"
#include "InputChannel.pb.h"
#include "InputEvent.pb.h"
#include "ServiceDiscoveryResponse.pb.h"
#include "TouchAction.pb.h"
#include <cstdint>
#include <cstdio>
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
#include <deque>
#include <vector>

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
  // A unique device name per instance lets the compositor's libinput always
  // recognize the freshly created device as a NEW device and open it. With a
  // fixed name, a restarted GetEvents creates a device that reuses the udev
  // name of the just-destroyed one, libinput conflates it with the zombie it
  // is still holding, and it keeps reading the dead fd - touches then silently
  // stop reaching the desktop even though the kernel device works fine.
  snprintf(uidev.name, sizeof(uidev.name), "AAServer Virtual Touchscreen %d",
           (int)getpid());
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

  // The compositor's libinput opens input devices when udev announces them.
  // When this process restarts, the previous uinput device is destroyed and the
  // new one takes its (reused) event node, but libinput can keep reading the
  // stale fd and never notice the swap, so touches silently stop reaching the
  // desktop. Replaying remove+add for just this device makes libinput
  // re-enumerate and open the new node. The sysfs node can take a moment to
  // appear, so retry the scan briefly.
  for (int attempt = 0; attempt < 20; ++attempt) {
    bool found = false;
    for (int i = 0; i < 64 && !found; ++i) {
      char path[128];
      snprintf(path, sizeof(path), "/sys/class/input/event%d/device/name", i);
      FILE *f = fopen(path, "r");
      if (!f)
        continue;
      char name[128] = {0};
      found = fgets(name, sizeof(name), f) &&
              strncmp(name, "AAServer Virtual Touchscreen", 28) == 0;
      fclose(f);
      if (found) {
        // Let udev/libinput process the initial creation before replaying.
        sleep(1);
        char cmd[256];
        snprintf(cmd, sizeof(cmd),
                 "udevadm trigger --action=remove --sysname-match=event%d; "
                 "sleep 1; "
                 "udevadm trigger --action=add --sysname-match=event%d",
                 i, i);
        if (system(cmd) != 0)
          cerr << "warning: udevadm trigger failed for event" << i << endl;
      }
    }
    if (found)
      break;
    usleep(100 * 1000);
  }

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

  // Create the uinput device exactly once and keep it alive across socket
  // reconnects. Re-creating it makes the kernel register a fresh evdev
  // instance; the compositor (labwc/libinput) can end up still reading the old
  // one, so touches silently stop landing on the desktop.
  int ufd = -1;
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

      if (ufd < 0)
        ufd = setupUinput(dw, dh);
      openInputChannel(sockFd);

      set<int32_t> activeSlots;
      map<int32_t, int> pidToSlot;
      map<int, int32_t> slotToPid;
      // The headunit reports a stationary secondary contact (pid 1) down in
      // every frame at a fixed position, even during single-finger gestures.
      // Injecting it makes the compositor/apps see a two-finger gesture for
      // every touch. Suppress any contact whose position has been identical for
      // kPhantomFrames consecutive frames; a real finger moves (or lifts)
      // within a frame or two.
      constexpr int kPhantomFrames = 20;
      map<int32_t, pair<int32_t, int32_t>> lastPos;
      map<int32_t, int> stillCount;
      // Stationary-phantom suppression, POSITION-anchored: no permanent pid
      // lock and no session-wide "has it ever moved" gate - both are wrong:
      //   * A permanent pid lock permanently kills a REAL finger that parks
      //     mid-pinch (its stillCount crosses kPhantomFrames while paused) -
      //     the "can't do multitouch at all anymore" regression.
      //   * A "never moved" gate lets the re-anchoring ghost (pid 1 drifts to a
      //     fresh anchor between gestures; obs2.log shows 21 distinct spots) slip
      //     past the lock and stay injected forever - the "touch locked up that
      //     never ends" regression.
      // The only discriminator that stays correct for both: suppress a contact
      // while, and only while, its position is unchanged for kPhantomFrames
      // consecutive frames. The instant it moves again, stillCount resets to 0
      // and it injects normally - so a real parked finger recovers the moment
      // it moves, and the ghost (stationary within every gesture) is lifted.
      std::deque<int> freeSlots;
      for (int s = 0; s < maxSlots; s++)
        freeSlots.push_back(s);

      auto releasePid = [&](int32_t pid) {
        auto it = pidToSlot.find(pid);
        if (it == pidToSlot.end())
          return;
        int slot = it->second;
        emit(ufd, EV_ABS, ABS_MT_SLOT, slot);
        emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, -1);
        pidToSlot.erase(it);
        slotToPid.erase(slot);
        freeSlots.push_back(slot);
        activeSlots.erase(pid);
        if (activeSlots.empty())
          emit(ufd, EV_KEY, BTN_TOUCH, 0);
      };

      auto clearAllContacts = [&]() {
        for (int s = 0; s < maxSlots; s++) {
          emit(ufd, EV_ABS, ABS_MT_SLOT, s);
          emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, -1);
        }
        emit(ufd, EV_KEY, BTN_TOUCH, 0);
        emit(ufd, EV_SYN, SYN_REPORT, 0);
      };

      // Returns true when the contact is a stationary phantom that must not be
      // injected (and should be lifted if it already is). Position tracking is
      // in scaled display coordinates; keep it in sync with the (0,0) skip.
      auto isPhantomPid = [&](int32_t pid, int32_t x, int32_t y) {
        auto it = lastPos.find(pid);
        bool moved = (it != lastPos.end() &&
                      (it->second.first != x || it->second.second != y));
        int sc = (it != lastPos.end() && !moved) ? stillCount[pid] + 1 : 0;
        stillCount[pid] = sc;
        lastPos[pid] = {x, y};
        return sc >= kPhantomFrames;
      };

      clearAllContacts();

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

        switch (action) {
        case tag::aas::Press:
        case tag::aas::Down: {
          set<int32_t> framePids;
          for (auto &tl : te.touch_location())
            framePids.insert(tl.pid());
          vector<int32_t> stale;
          for (int32_t p : activeSlots)
            if (framePids.find(p) == framePids.end())
              stale.push_back(p);
          for (int32_t p : stale)
            releasePid(p);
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
            if (x == 0 && y == 0)
              continue;
            if (isPhantomPid(pid, x, y)) {
              releasePid(pid);
              continue;
            }
            int slot;
            if (pidToSlot.find(pid) != pidToSlot.end()) {
              slot = pidToSlot[pid];
            } else {
              if (freeSlots.empty()) {
                int32_t owner = slotToPid.begin()->second;
                releasePid(owner);
              }
              slot = freeSlots.front();
              freeSlots.pop_front();
              pidToSlot[pid] = slot;
              slotToPid[slot] = pid;
            }
            emit(ufd, EV_ABS, ABS_MT_SLOT, slot);
            emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, pid);
            emit(ufd, EV_ABS, ABS_MT_POSITION_X, x);
            emit(ufd, EV_ABS, ABS_MT_POSITION_Y, y);
            emit(ufd, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
            if (activeSlots.empty())
              emit(ufd, EV_KEY, BTN_TOUCH, 1);
            activeSlots.insert(pid);
          }
          break;
        }
        case tag::aas::Drag: {
          for (auto &tl : te.touch_location()) {
            int32_t pid = tl.pid();
            if (pidToSlot.find(pid) == pidToSlot.end())
              continue;
            int32_t x = tl.x();
            int32_t y = tl.y();
            if (scaling) {
              x = (int32_t)((int64_t)x * dw / hw);
              y = (int32_t)((int64_t)y * dh / hh);
            }
            cout << "touch action=" << (int)action << " x=" << tl.x()
                 << " y=" << tl.y() << " -> " << x << "," << y << " pid=" << pid
                 << endl;
            if (x == 0 && y == 0)
              continue;
            if (isPhantomPid(pid, x, y)) {
              releasePid(pid);
              continue;
            }
            int slot = pidToSlot[pid];
            emit(ufd, EV_ABS, ABS_MT_SLOT, slot);
            emit(ufd, EV_ABS, ABS_MT_POSITION_X, x);
            emit(ufd, EV_ABS, ABS_MT_POSITION_Y, y);
          }
          break;
        }
        case tag::aas::Release:
        case tag::aas::Up: {
          for (auto &tl : te.touch_location()) {
            int32_t pid = tl.pid();
            cout << "touch action=" << (int)action << " x=" << tl.x()
                 << " y=" << tl.y() << " pid=" << pid << endl;
             releasePid(pid);
             // No stationary-frame decay here. The phantom never moves and
             // never lifts across the entire headunit session; halving its
             // history on every release re-arms it for ~half a second at the
             // start of every single touch (exactly the bug being reported).
             // stillCount only ever resets when the contact actually moves.
           }
          break;
        }
        }
        emit(ufd, EV_SYN, SYN_REPORT, 0);
      }
    } catch (const exception &e) {
      cerr << "GetEvents: " << e.what() << ", reconnecting" << endl;
      close(sockFd);
      sleep(1);
    }
  }
}
