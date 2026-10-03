#include "Channel.pb.h"
#include "InputChannel.pb.h"
#include "InputEvent.pb.h"
#include "ServiceDiscoveryResponse.pb.h"
#include "TouchAction.pb.h"
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <fcntl.h>
#include <iostream>
#include <linux/input.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <set>
#include <map>
#include <deque>
#include <utility>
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

// The headunit streams Drag frames continuously while a contact is down, so no
// traffic at all for this long means nothing is being held any more. Without
// this a dropped socket or a wedged headunit leaves a contact down forever -
// the original "stuck touch that never ends".
//
// This also has to cover the headunit's habit of simply never sending the Up
// for a second finger: measured live, 8 of 19 Down actions for the second
// pointer had no matching Up, and every watchdog firing found exactly that one
// orphan still down. At 3000 ms that left a finger sitting on the desktop for
// three seconds after most two-finger gestures, which reads as a stuck touch.
//
// The floor is set by the largest legitimate gap in the stream rather than the
// typical one. Measured over a live session the inter-frame gaps were p50 17 ms,
// p90 52 ms, p99 633 ms and max 938 ms, so anything under ~1 s would start
// cutting off fingers that are legitimately held still. Tune with --idle-ms.
constexpr int kDefaultIdleMs = 1000;

// uinput ABS_MT_TRACKING_ID max, see setupUinput().
constexpr int32_t kMaxTrackingId = 65535;

int64_t nowMs() {
  return chrono::duration_cast<chrono::milliseconds>(
             chrono::steady_clock::now().time_since_epoch())
      .count();
}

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

// When --log is given the per-event trace also goes to a file. The daemon
// runs GetEvents with its stdio on a socket, so the wire view is otherwise
// not readable while a touch is stuck.
ofstream logFile;

int main(int argc, char **argv) {
  if (argc < 2) {
    cout << "Usage: GetEvents <socket> [--headunit WxH] [--display WxH]"
         << endl;
    cout << "  --headunit WxH  headunit touch coordinate space (for scaling)"
         << endl;
    cout << "  --display  WxH  wayland display resolution (uinput device size)"
         << endl;
    cout << "  --idle-ms    N  lift everything if no touch event arrives for N ms"
         << endl;
    cout << "               (default " << kDefaultIdleMs << ")" << endl;
    cout << "  If --headunit not specified, parsed from service descriptor"
         << endl;
    cout << "  If --display not specified, no scaling (uinput = headunit)"
         << endl;
    exit(1);
  }

  string logPath;
  int idleMs = kDefaultIdleMs;
  for (int i = 2; i < argc; i++) {
if (string(argv[i]) == "--idle-ms" && i + 1 < argc) {
      idleMs = atoi(argv[++i]);
      cout << "idle watchdog: " << idleMs << " ms" << endl;
    } else if (string(argv[i]) == "--log" && i + 1 < argc) {
      logPath = argv[++i];
      cout << "log: " << logPath << endl;
    }
  }

  auto trace = [&](const string &line) {
    cout << line << endl;
    if (logFile.is_open()) {
      logFile << line << "\n";
      logFile.flush();
    }
  };

  if (!logPath.empty()) {
    logFile.open(logPath, ios::app);
    if (!logFile.is_open()) {
      cerr << "GetEvents: cannot open log " << logPath << endl;
      exit(1);
    }
    trace("---- GetEvents start ----");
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

  // ------------------------------------------------------------------
  // Touch state
  //
  // touch_location is a snapshot of every contact the headunit currently holds
  // down, not a delta, and touch_index names the single entry that touch_action
  // applies to - the rest have merely moved. Android Auto rejects an input
  // report whose touch_index is >= touch_location.size() (see the client's
  // decoder), and this headunit does send one on every event.
  //
  // Ignoring touch_index is what made touch stick. Applying the action to
  // *every* entry re-pressed contacts that were already down each time an
  // additional finger landed, and lifted all of them whenever any one of them
  // was released.
  //
  // This state deliberately lives outside the connect/retry loop below: the
  // uinput device outlives the socket, so a contact that is down when the
  // socket dies must still be lifted, and a reconnect must not inherit it.
  struct Contact {
    int slot;
    int trackingId;
  };
  map<int32_t, Contact> contacts; // headunit pid -> contact on the wire
  map<int, int32_t> slotToPid;
  set<int> freeSlots;
  for (int i = 0; i < maxSlots; i++)
    freeSlots.insert(i);
  bool warnedNoIndex = false;
  int nextTrackingId = 1;

  // Hand out our own tracking ids instead of forwarding the headunit pids.
  // Linux caps MT slots at 16 bit, and a headunit is free to reuse a pid for a
  // different finger, which would make libinput miss the lift.
  auto allocTrackingId = [&]() -> int {
    for (int tries = 0; tries <= kMaxTrackingId; tries++) {
      int candidate = nextTrackingId;
      nextTrackingId = nextTrackingId >= kMaxTrackingId ? 1 : nextTrackingId + 1;
      bool taken = false;
      for (auto &kv : contacts)
        if (kv.second.trackingId == candidate) {
          taken = true;
          break;
        }
      if (!taken)
        return candidate;
    }
    return nextTrackingId;
  };

  // BTN_TOUCH must be emitted at most once per frame and must always agree
  // with whether anything is actually held. Deriving it per press/release
  // instead lets a release and the next press inside one frame emit
  // BTN_TOUCH 0 followed by BTN_TOUCH 1, which leaves libinput with a touch
  // that starts and ends in the same frame and never gets released - the
  // finger stays stuck on the desktop.
  bool touchActive = false;
  auto syncBtnTouch = [&]() {
    bool want = !contacts.empty();
    if (want == touchActive)
      return;
    emit(ufd, EV_KEY, BTN_TOUCH, want ? 1 : 0);
    touchActive = want;
  };

  auto releasePid = [&](int32_t pid) {
    auto it = contacts.find(pid);
    if (it == contacts.end())
      return;
    trace("  uinput release pid=" + to_string(pid) + " slot=" +
          to_string(it->second.slot));
    emit(ufd, EV_ABS, ABS_MT_SLOT, it->second.slot);
    emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, -1);
    bool wasLast = contacts.size() == 1;
    slotToPid.erase(it->second.slot);
    freeSlots.insert(it->second.slot);
    contacts.erase(it);
    (void)wasLast;
  };

  auto pressPid = [&](int32_t pid, int32_t x, int32_t y) {
    if (contacts.count(pid) || freeSlots.empty())
      return;
    int slot = *freeSlots.begin();
    trace("  uinput press pid=" + to_string(pid) + " slot=" +
          to_string(slot) + " at " + to_string(x) + "," + to_string(y));
    freeSlots.erase(freeSlots.begin());
    int trackingId = allocTrackingId();
    emit(ufd, EV_ABS, ABS_MT_SLOT, slot);
    emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, trackingId);
    emit(ufd, EV_ABS, ABS_MT_POSITION_X, x);
    emit(ufd, EV_ABS, ABS_MT_POSITION_Y, y);
    contacts[pid] = {slot, trackingId};
    slotToPid[slot] = pid;
  };

  auto movePid = [&](int32_t pid, int32_t x, int32_t y) {
    auto it = contacts.find(pid);
    if (it == contacts.end())
      return;
    emit(ufd, EV_ABS, ABS_MT_SLOT, it->second.slot);
    emit(ufd, EV_ABS, ABS_MT_POSITION_X, x);
    emit(ufd, EV_ABS, ABS_MT_POSITION_Y, y);
  };

  auto clearAllContacts = [&]() {
    while (!contacts.empty())
      releasePid(contacts.begin()->first);
    // Sweep every slot, not just the ones we know about. A freshly created
    // uinput device reports ABS_MT_TRACKING_ID = 0 in every slot, which
    // libinput reads as a finger down in slot 0, so the device has to be told
    // explicitly that nothing is held - on the first connect, after a socket
    // error, and when the idle watchdog fires.
    for (int s = 0; s < maxSlots; s++) {
    trace("  uinput sweep slot " + to_string(s));
      emit(ufd, EV_ABS, ABS_MT_SLOT, s);
      emit(ufd, EV_ABS, ABS_MT_TRACKING_ID, -1);
    }
    syncBtnTouch();
    emit(ufd, EV_SYN, SYN_REPORT, 0);
  };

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
      clearAllContacts();

      uint8_t buffer[maxBufSize];

      while (true) {
        // Wait for the next packet, but never forever. The headunit streams
        // Drag frames continuously while a contact is down, so no traffic at
        // all for idleMs means nothing is really held any more. Without this a
        // wedged headunit or a dropped socket leaves a contact down until the
        // next reconnect - the original "stuck touch that never ends".
        struct pollfd pfd = {sockFd, POLLIN, 0};
        int pr = poll(&pfd, 1, idleMs);
        if (pr < 0) {
          if (errno == EINTR)
            continue;
          throw runtime_error("poll failed");
        }
        if (pr == 0) {
          if (!contacts.empty()) {
            cerr << "watchdog: no touch event for " << idleMs
                 << "ms with " << contacts.size()
                 << " contact(s) down, releasing" << endl;
            clearAllContacts();
          }
          continue;
        }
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
        int64_t t = nowMs();

        // Decode into a list that keeps the raw array index, because
        // touch_index refers to the headunit's array positions. The headunit
        // zero-fills the unused tail of a fixed-size array, and those padding
        // entries reuse pid 0 - leaving them in would make an already released
        // pid 0 look like it is still reported and its contact would never be
        // lifted.
        vector<tuple<int32_t, int32_t, int32_t, bool>> locs; // pid, x, y, pad
        locs.reserve(te.touch_location_size());
        for (auto &tl : te.touch_location()) {
          int32_t rx = (int32_t)tl.x(), ry = (int32_t)tl.y();
          int32_t x = rx, y = ry;
          if (scaling) {
            x = (int32_t)((int64_t)rx * dw / hw);
            y = (int32_t)((int64_t)ry * dh / hh);
          }
          if (x < 0)
            x = 0;
          if (y < 0)
            y = 0;
          if (x > (int32_t)dw - 1)
            x = (int32_t)dw - 1;
          if (y > (int32_t)dh - 1)
            y = (int32_t)dh - 1;
          locs.push_back(make_tuple(tl.pid(), x, y, rx == 0 && ry == 0));
        }

        // Resolve which entry the action belongs to. Android Auto rejects an
        // input report whose touch_index is outside touch_location, so a
        // well-behaved headunit always points at a real contact.
        //
        // A headunit that sends no touch_index at all gets the old behaviour of
        // applying the action to every reported contact, which is wrong for
        // multitouch but is the only thing that can be guessed. An index that is
        // out of range, or that points at a zero-filled padding slot, is
        // treated as naming no contact: down/up actions are then left to the
        // stale sweep and the self-heal below rather than being smeared over
        // contacts that did not ask for them.
        int actionIdx = -1;
        bool perPointer = false;
        if (te.has_touch_index()) {
          int32_t idx = te.touch_index();
          if (idx >= 0 && idx < (int32_t)locs.size() && !get<3>(locs[idx])) {
            actionIdx = idx;
            perPointer = true;
          } else if (!warnedNoIndex) {
            warnedNoIndex = true;
            cerr << "warning: touch_index " << idx << " of " << locs.size()
                 << " reported touch locations names no contact, ignoring it"
                 << endl;
          }
        } else {
          perPointer = false;
        }

        trace("touch action=" + to_string((int)action) + " idx=" +
              to_string(actionIdx < 0 ? -1 : actionIdx) + " n=" +
              to_string(locs.size()));

        set<int32_t> framePids;
        vector<tuple<int32_t, int32_t, int32_t>> toPress, toMove;
        vector<int32_t> toRelease;

        for (int i_ = 0; i_ < (int)locs.size(); ++i_) {
          auto [pid, x, y, pad] = locs[i_];
          if (pad)
            continue;
          framePids.insert(pid);
          bool actioned = !perPointer || (i_ == actionIdx);
          bool down = false, up = false;
          if (actioned) {
            switch (action) {
            case tag::aas::Press:
            case tag::aas::Down:
              down = true;
              break;
            case tag::aas::Release:
            case tag::aas::Up:
              up = true;
              break;
            default: // Drag, and any action we do not know
              break;
            }
          }
          trace("  ptr[" + to_string(i_) + "] pid=" + to_string(pid) + " -> " +
                to_string(x) + "," + to_string(y) + (actioned ? " *" : "") +
                (pad ? " PAD" : "") + (down ? " DOWN" : up ? " UP" : ""));
          if (down)
            toPress.push_back(make_tuple(pid, x, y));
          else if (up)
            toRelease.push_back(pid);
          else if (contacts.count(pid))
            toMove.push_back(make_tuple(pid, x, y));
          // Reported but never pressed: ignore it. The headunit keeps a
          // second pointer in touch_location at a fixed anchor with no action
          // attached, on every single-finger gesture. Inventing a contact for
          // it here is what made every one-finger pan arrive as a two-finger
          // pinch. Only an explicit Press/Down may create a contact.
        }

        // Press is by definition the first contact, so nothing else may still
        // be held; Release is by definition the last one. Enforcing that keeps
        // the evdev stream consistent with what libinput expects and clears
        // contacts the headunit forgot about.
        if (perPointer && (action == tag::aas::Press ||
                           action == tag::aas::Release))
          for (auto &kv : contacts)
            toRelease.push_back(kv.first);

        // Anything held that the headunit no longer reports has vanished
        // without a release. This used to run only for Press/Down, so a contact
        // that disappeared in the middle of a run of Drag frames stayed down
        // until the next reconnect.
        for (auto &kv : contacts)
          if (!framePids.count(kv.first))
            toRelease.push_back(kv.first);

        // Lift first so slots are free for the presses below.
        for (int32_t pid : toRelease)
          releasePid(pid);
        for (auto &[pid, x, y] : toPress)
          pressPid(pid, x, y);
        for (auto &[pid, x, y] : toMove)
          movePid(pid, x, y);

        syncBtnTouch();
        emit(ufd, EV_SYN, SYN_REPORT, 0);
      }

    } catch (const exception &e) {
      cerr << "GetEvents: " << e.what() << ", reconnecting" << endl;
      clearAllContacts();
      close(sockFd);
      sleep(1);
    }
  }
}
