// Distributed under GPLv3 only as specified in repository's root LICENSE file

#include "VideoChannelHandler.h"
#include "ChannelHandler.h"
#include "enums.h"
#include "utils.h"
#include <boost/range/algorithm/max_element.hpp>
#include <chrono>
#include <fstream>
#include <gst/gstelement.h>
#include <gst/gstmemory.h>
#include <gst/gstpad.h>
#include <gst/gstutils.h>
#include <iostream>
#include <sys/stat.h>

#include <linux/types.h>

using namespace std;

// FNV-1a 64 over every 32nd byte: cheap enough (~0.2 ms/frame) that a static
// screen is not slowed down, yet a real picture change flips the hash.
static uint64_t sampleFrameHash(const uint8_t *data, gsize size) {
  uint64_t h = 1469598103934665603ULL;
  for (gsize i = 0; i < size; i += 32) {
    h ^= data[i];
    h *= 1099511628211ULL;
  }
  return h;
}

GstFlowReturn VideoChannelHandler::new_sample(GstElement *sink,
                                              VideoChannelHandler *_this) {
  GstSample *sample;
  g_signal_emit_by_name(sink, "pull-sample", &sample);
  if (!sample) {
    cout << "NOSAMPLE" << endl;
    return GST_FLOW_ERROR;
  }
  auto buffer = gst_sample_get_buffer(sample);

  if (_this->videoPaused.load()) {
    gst_sample_unref(sample);
    return GST_FLOW_OK;
  }

  if (_this->firstSample) {
    _this->firstSample = false;
    _this->openChannel();
  }

  GstMapInfo map;
  gst_buffer_map(buffer, &map, GST_MAP_READ);
  vector<uint8_t> msgToHeadunit;
  {
    // Cache the encoded frame so the repeater loop can re-send it verbatim
    // while the picture is static (see repeaterLoop).
    unique_lock<mutex> lk(_this->streamMutex);
    _this->lastEncodedFrame.assign(map.data, map.data + map.size);
    _this->haveCachedFrame = true;
    // A frame just came out of the encoder after a focus regain: the encoder
    // was set to emit an IDR (key-int-max=1); restore the normal interval.
    if (_this->keyPending.exchange(false)) {
      if (_this->x264enc)
        g_object_set(_this->x264enc, "key-int-max", 10, NULL);
    }
    if (buffer->pts != -1) {
      // The shm PTS carries the feeder's clock, which is offset from this
      // host's monotonic clock by a large (and arbitrary) amount. Sending that
      // absolute value makes the headunit schedule every frame far in the
      // future, which shows up as tens of seconds of video latency. Use this
      // host's monotonic clock (microseconds) instead, keeping the outgoing
      // value monotonic across stalls/restarts. (Tested 2026-10-09: epoch-ms
      // and a millisecond timeline both made the headunit buffer *more*, so
      // microseconds is retained.)
      int64_t pts = g_get_monotonic_time();
      if (pts > _this->lastPts)
        _this->lastPts = pts;
    }
    _this->lastEncodedAt = chrono::steady_clock::now();

    if (!videoTimestamp || buffer->pts == -1) {
      pushBackInt16(msgToHeadunit, MediaMessageType::MediaIndication);
    } else {
      pushBackInt16(msgToHeadunit,
                    MediaMessageType::MediaWithTimestampIndication);
      pushBackInt64(msgToHeadunit, _this->lastPts);
    }
  }
  copy(map.data, map.data + map.size, back_inserter(msgToHeadunit));
  gst_buffer_unmap(buffer, &map);
  // Hold the frame until the headunit has acked enough earlier ones. The wait
  // blocks this streaming thread, so the upstream leaky queues shed raw frames
  // instead of the encoder producing frames that never leave this host.
  if (!_this->acquireSendSlot(VideoChannelHandler::ackWaitMs)) {
    // The headunit has stalled (no acks) and this frame is not the periodic
    // probe: drop it rather than feeding a backed-up receive path.
    gst_sample_unref(sample);
    return GST_FLOW_OK;
  }
  _this->sendToHeadunit(_this->channelId,
                        EncryptionType::Encrypted | FrameType::Bulk,
                        msgToHeadunit);

  gst_sample_unref(sample);
  return GST_FLOW_OK;
}

GstPadProbeReturn VideoChannelHandler::dupProbe(GstPad *pad,
                                                GstPadProbeInfo *info,
                                                gpointer user_data) {
  auto *_this = static_cast<VideoChannelHandler *>(user_data);
  if (!(GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER))
    return GST_PAD_PROBE_OK;
  // While the headunit shows its own UI (native focus) no video is streamed
  // at all; dropping here keeps the encoder idle but the pipeline warm.
  if (_this->videoPaused.load())
    return GST_PAD_PROBE_DROP;
  // Keep the encoder running at the full frame rate (see dedupRawFrames).
  if (!dedupRawFrames)
    return GST_PAD_PROBE_OK;
  GstBuffer *buf = GST_PAD_PROBE_INFO_BUFFER(info);
  GstMapInfo map;
  if (!gst_buffer_map(buf, &map, GST_MAP_READ))
    return GST_PAD_PROBE_OK;
  uint64_t hash = sampleFrameHash(map.data, map.size);
  gst_buffer_unmap(buf, &map);

  unique_lock<mutex> lk(_this->streamMutex);
  auto now = chrono::steady_clock::now();
  bool duplicate = _this->havePrevHash && hash == _this->prevHash;
  // A static picture would otherwise never reach the encoder again, so the
  // headunit would only ever see the one cached frame (no periodic keyframes)
  // and can latch onto a stale image. Let a frame through at least every
  // staticRefreshMs regardless of content to keep the stream (and its
  // key-int-max interval) advancing.
  if (duplicate &&
      now - _this->lastAllowedAt <
          chrono::milliseconds(staticRefreshMs))
    return GST_PAD_PROBE_DROP;
  _this->prevHash = hash;
  _this->havePrevHash = true;
  _this->lastAllowedAt = now;
  return GST_PAD_PROBE_OK;
}

void VideoChannelHandler::repeaterLoop(VideoChannelHandler *_this) {
  while (!_this->repeaterStop.load()) {
    this_thread::sleep_for(chrono::milliseconds(100));
    if (_this->videoPaused.load())
      continue;
    vector<uint8_t> msg;
    {
      unique_lock<mutex> lk(_this->streamMutex);
      if (!_this->haveCachedFrame)
        continue;
      auto idle = chrono::steady_clock::now() - _this->lastEncodedAt;
      // Only a true stall (no encoded frame for staticRefreshMs) needs a
      // keepalive. The dedup probe already lets a frame through every
      // staticRefreshMs, so during normal motion the encoder supplies frames
      // and this must stay silent: sending extra frames on top of the encoder
      // doubled the rate (~60fps) and the headunit's decoder could not keep
      // up, which built up ~30s of latency.
      if (idle < chrono::milliseconds(staticRefreshMs))
        continue;
      if (videoTimestamp) {
        auto nowUs = g_get_monotonic_time();
        if (nowUs > _this->lastPts)
          _this->lastPts = nowUs;
        pushBackInt16(msg, MediaMessageType::MediaWithTimestampIndication);
        pushBackInt64(msg, _this->lastPts);
      } else {
        pushBackInt16(msg, MediaMessageType::MediaIndication);
      }
      copy(_this->lastEncodedFrame.begin(), _this->lastEncodedFrame.end(),
           back_inserter(msg));
    }
    // Keepalives must not break pacing: if the headunit still owes us acks,
    // skip this tick - the next encoder sample (or a later tick) will go out.
    if (!_this->acquireSendSlot(0))
      continue;
    _this->sendToHeadunit(_this->channelId,
                          EncryptionType::Encrypted | FrameType::Bulk, msg);
  }
}

// Reserves the right to put one more frame on the wire. waitMs == 0 polls
// (used by the repeater keepalive, which simply skips its tick); a positive
// wait blocks up to that long for an ack and then sends anyway, so a headunit
// that never acks degrades to "send every ackWaitMs" instead of freezing.
bool VideoChannelHandler::acquireSendSlot(int waitMs) {
  unique_lock<mutex> lk(gateMutex);
  auto ready = [this] { return framesInFlight < maxFramesInFlight; };
  if (framesInFlight >= maxFramesInFlight) {
    if (waitMs <= 0)
      return false;
    if (!gateCv.wait_for(lk, chrono::milliseconds(waitMs), ready)) {
      // No ack within the timeout.
      if (consecutiveTimeouts < ackStallTimeouts)
        consecutiveTimeouts++;
      if (consecutiveTimeouts >= ackStallTimeouts) {
        // Stalled: throttle to one probe frame per stallProbeMs so a dead
        // headunit cannot be flooded (which would wedge sendQueue and take
        // the ping/control traffic down with it).
        stalled = true;
        if (chrono::steady_clock::now() - lastSendAt <
            chrono::milliseconds(stallProbeMs)) {
          return false;
        }
      }
      // Clamp instead of counting this frame, so that a long ack outage cannot
      // make the counter drift out of reach and freeze pacing once acks resume.
      framesInFlight = maxFramesInFlight;
      lastSendAt = chrono::steady_clock::now();
      return true;
    }
    // Woken by an ack before the timeout: ack path is healthy again.
    consecutiveTimeouts = 0;
    stalled = false;
  }
  framesInFlight++;
  lastSendAt = chrono::steady_clock::now();
  return true;
}

void VideoChannelHandler::onMediaAck() {
  unique_lock<mutex> lk(gateMutex);
  if (framesInFlight > 0)
    framesInFlight--;
  // Acks are flowing again: leave the stalled state immediately.
  consecutiveTimeouts = 0;
  stalled = false;
  gateCv.notify_all();
}

void VideoChannelHandler::resetSendGate() {
  unique_lock<mutex> lk(gateMutex);
  framesInFlight = 0;
  consecutiveTimeouts = 0;
  stalled = false;
  lastSendAt = chrono::steady_clock::now();
  gateCv.notify_all();
}

static bool mixerSocketExists() {
  struct stat st;
  return stat("/tmp/aacs_mixer", &st) == 0;
}
// Returns the (device, inode) identity of the mixer socket. screencast2snowmix
// unlinks and recreates it on every restart, so a changed identity means the
// shmsrc is now attached to a dead shared memory segment.
static bool mixerSocketIdentity(dev_t &dev, ino_t &ino) {
  struct stat st;
  if (stat("/tmp/aacs_mixer", &st) != 0)
    return false;
  dev = st.st_dev;
  ino = st.st_ino;
  return true;
}

static void error_cb(GstBus *bus, GstMessage *msg, VideoChannelHandler *_this) {
  cout << "ERROR" << endl;
}

void VideoChannelHandler::createPipeline() {
  if (pipeline)
    return;
  if (!mixerSocketExists())
    return;  // watchdogLoop will retry

  pipeline = gst_pipeline_new("main-pipeline");

  auto app_sink = gst_element_factory_make("appsink", "app_sink");
  g_object_set(app_sink, "emit-signals", TRUE, "sync", FALSE, NULL);
  g_signal_connect(app_sink, "new-sample", G_CALLBACK(new_sample), this);

  auto queue = gst_element_factory_make("queue", "queue");
  g_object_set(queue, "max-size-buffers", 2, "leaky", 2, NULL);
  auto videoconvert = gst_element_factory_make("videoconvert", "videoconvert");
  auto videoscale = gst_element_factory_make("videoscale", "videoscale");
  auto videorate = gst_element_factory_make("videorate", "videorate");
  // drop-only: videorate is a frame *generator*. The shmsrc delivers fewer
  // buffers per second than the negotiated 30 fps, so a generating videorate
  // duplicates the previous frame to fill the timeline - which silently undid
  // dupProbe and fed x264 15-30 fps of identical frames (~120 kB/s of pure
  // keyframes for a static desktop). With drop-only it can only remove frames.
  g_object_set(G_OBJECT(videorate), "drop-only", TRUE, NULL);
  auto x264enc = gst_element_factory_make("x264enc", "x264enc");
  g_object_set(x264enc, "speed-preset", 0, "key-int-max", 10, "tune", 0x80,
               "bitrate", 4000, "rc-lookahead", 0, "sync-lookahead", 0,
               "sliced-threads", TRUE, "threads", 4, NULL);
  {
    unique_lock<mutex> lk(streamMutex);
    this->x264enc = x264enc;
  }
  // 2026-10-09: tried 1920x720 to match the advertised H720, but the headunit
  // then showed the top cropped and a green (unfilled) band at the bottom, so
  // its video surface really is 1080 tall. Keep 1920x1080 with the content
  // letterboxed into the middle 720 rows (videobox below).
  auto h264caps = gst_caps_new_simple(
      "video/x-h264", "stream-format", G_TYPE_STRING, "byte-stream", "profile",
      G_TYPE_STRING, "baseline", "width", G_TYPE_INT, 1920, "height",
      G_TYPE_INT, 1080, "framerate", GST_TYPE_FRACTION, 30, 1, NULL);
  auto capsfilter_h264 =
      gst_element_factory_make("capsfilter", "capsfilter_h264");
  g_object_set(capsfilter_h264, "caps", h264caps, NULL);
  auto rawcaps =
      gst_caps_new_simple("video/x-raw", "width", G_TYPE_INT, 1920, "height",
                          G_TYPE_INT, 720, "framerate", GST_TYPE_FRACTION, 30,
                          1, "format", G_TYPE_STRING, "I420", NULL);
  auto capsfilter_pre =
      gst_element_factory_make("capsfilter", "capsfilter_pre");
  g_object_set(capsfilter_pre, "caps", rawcaps, NULL);

  // Padding to reach 1080 tall from the 720-tall content (negative = pad).
  auto videobox = gst_element_factory_make("videobox", "videobox");
  g_object_set(G_OBJECT(videobox), "top", -180, "bottom", -180, NULL);

  auto shmsrc = gst_element_factory_make("shmsrc", "shmsrc");
  g_object_set(G_OBJECT(shmsrc), "socket-path", "/tmp/aacs_mixer", NULL);
  g_object_set(G_OBJECT(shmsrc), "is-live", TRUE, NULL);
  g_object_set(G_OBJECT(shmsrc), "do-timestamp", TRUE, NULL);
  auto queue_snowmix = gst_element_factory_make("queue", "queue_snowmix");
  g_object_set(G_OBJECT(queue_snowmix), "leaky", 2, NULL);
  g_object_set(G_OBJECT(queue_snowmix), "max-size-buffers", 2, NULL);
  auto snowmixcaps =
      gst_caps_new_simple("video/x-raw", "width", G_TYPE_INT, 1280, "height",
                          G_TYPE_INT, 480, "framerate", GST_TYPE_FRACTION, 30,
                          1, "format", G_TYPE_STRING, "BGRA", NULL);
  auto capsfilter_snowmix =
      gst_element_factory_make("capsfilter", "capsfilter_snowmix");
  g_object_set(capsfilter_snowmix, "caps", snowmixcaps, NULL);

  gst_bin_add_many(GST_BIN(pipeline), shmsrc, queue_snowmix, capsfilter_snowmix,
                   videoconvert, videoscale, videorate, capsfilter_pre, videobox,
                   queue, x264enc, capsfilter_h264, app_sink, NULL);

  GSTCHECK(gst_element_link_many(shmsrc, queue_snowmix, capsfilter_snowmix,
                                 videoconvert, videoscale, videorate,
                                 capsfilter_pre, videobox, queue,
                                 x264enc, capsfilter_h264, app_sink, NULL));
  gst_caps_unref(h264caps);
  gst_caps_unref(rawcaps);
  gst_caps_unref(snowmixcaps);

  // Drop identical raw frames before the encoder (videoscaling chain is the
  // first place the (BGRA) buffers can be cheaply compared). Static content
  // is then re-sent by repeaterLoop from the cached encoded frame.
  GstPad *shmsrc_srcpad = gst_element_get_static_pad(shmsrc, "src");
  gst_pad_add_probe(shmsrc_srcpad, GST_PAD_PROBE_TYPE_BUFFER, dupProbe, this,
                    nullptr);
  gst_object_unref(shmsrc_srcpad);

  auto bus = gst_element_get_bus(pipeline);
  gst_bus_add_signal_watch(bus);
  g_signal_connect(G_OBJECT(bus), "message::error", (GCallback)error_cb, this);
  gst_object_unref(bus);

  gst_element_set_state(pipeline, GST_STATE_PLAYING);

  dev_t dev;
  ino_t ino;
  if (mixerSocketIdentity(dev, ino)) {
    mixerDev = dev;
    mixerIno = ino;
    haveMixerIdentity = true;
  }
}

void VideoChannelHandler::restartPipeline(bool reconnect) {
  if (!pipeline) {
    createPipeline();
    return;
  }
  auto bus = gst_element_get_bus(pipeline);
  gst_bus_remove_signal_watch(bus);
  gst_object_unref(bus);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
  pipeline = nullptr;
  {
    unique_lock<mutex> lk(streamMutex);
    x264enc = nullptr;
  }
  if (!reconnect) {
    // A fresh start (e.g. the phone reconnected) needs a new channel setup and
    // must not resend a frame from the previous session.
    firstSample = true;
    channelOpened = false;
    gotSetupResponse = false;
  }
  {
    unique_lock<mutex> lk(streamMutex);
    if (!reconnect) {
      lastEncodedFrame.clear();
      haveCachedFrame = false;
      videoPaused = false;
    }
    havePrevHash = false;
  }
  // Frames from the old pipeline will never be acked now; a stale counter
  // would block the new pipeline for ackWaitMs per frame until it drains.
  resetSendGate();
  cv.notify_all();
  createPipeline();
}

void VideoChannelHandler::watchdogLoop(VideoChannelHandler *_this) {
  // shmsrc cannot start if /tmp/aacs_mixer doesn't exist yet (e.g. at boot,
  // when the phone connects before screencast2snowmix has created the socket).
  // A failed start lands the pipeline in PAUSED and it never recovers on its
  // own, so rebuild it until it reaches PLAYING.
  while (!_this->watchdogStop.load()) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    if (!_this->pipeline) {
      // Pipeline was never created (e.g. /tmp/aacs_mixer did not exist when
      // the VideoChannelHandler was constructed). Retry until the mixer
      // socket appears so the video pipeline connects to the screencast.
      _this->createPipeline();
      continue;
    }

    // The feeder restarts recreate the mixer socket/shm. shmsrc keeps reading
    // the old (now unlinked) segment and the pipeline stays PLAYING, so the
    // state check below would never fire. Detect the identity change and
    // rebuild, keeping the channel open and the last frame cached.
    dev_t dev;
    ino_t ino;
    if (mixerSocketIdentity(dev, ino)) {
      if (!_this->haveMixerIdentity) {
        _this->mixerDev = dev;
        _this->mixerIno = ino;
        _this->haveMixerIdentity = true;
      } else if (dev != _this->mixerDev || ino != _this->mixerIno) {
        _this->restartPipeline(true);
        continue;
      }
    }

    GstState state;
    GstState pending;
    gst_element_get_state(_this->pipeline, &state, &pending,
                          100 * GST_MSECOND);
    if (state != GST_STATE_PLAYING && mixerSocketExists()) {
      _this->restartPipeline();
    }
  }
}

VideoChannelHandler::VideoChannelHandler(uint8_t channelId)
    : ChannelHandler(channelId) {
  cout << "VideoChannelHandler: " << (int)channelId << endl;
  channelOpened = false;
  firstSample = true;
  pipeline = nullptr;
  watchdogStop = true;
  createPipeline();
  watchdogStop = false;
  watchdogThread = std::thread(watchdogLoop, this);
  repeaterStop = false;
  repeaterThread = std::thread(repeaterLoop, this);
}

VideoChannelHandler::~VideoChannelHandler() {
  watchdogStop = true;
  repeaterStop = true;
  if (watchdogThread.joinable())
    watchdogThread.join();
  if (repeaterThread.joinable())
    repeaterThread.join();
  if (pipeline) {
    auto bus = gst_element_get_bus(pipeline);
    gst_bus_remove_signal_watch(bus);
    gst_object_unref(bus);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
    pipeline = nullptr;
  }
}

void VideoChannelHandler::openChannel() {
  channelOpened = true;
  ChannelHandler::openChannel();
  // New channel session: any in-flight counters belonged to the old one.
  resetSendGate();
  gotSetupResponse = false;
  sendSetupRequest();
  if (!expectSetupResponse()) {
    std::cout << "VideoChannelHandler: setup response timeout" << std::endl;
    return;
  }
}

void VideoChannelHandler::disconnected(int clientId) {
  // In-flight frames will never be acked on a dead connection; clear the
  // counter so a reconnect cannot start out gated by a stale deficit.
  resetSendGate();
}

void VideoChannelHandler::sendSetupRequest() {
  std::vector<uint8_t> plainMsg;
  pushBackInt16(plainMsg, MediaMessageType::SetupRequest);
  plainMsg.push_back(0x08);
  plainMsg.push_back(0x03);
  sendToHeadunit(channelId, FrameType::Bulk | EncryptionType::Encrypted,
                 plainMsg);
}

bool VideoChannelHandler::expectSetupResponse() {
  std::unique_lock<std::mutex> lk(m);
  return cv.wait_for(lk, std::chrono::seconds(5),
                     [=] { return gotSetupResponse; });
}

void VideoChannelHandler::sendStartIndication() {
  std::vector<uint8_t> plainMsg;
  pushBackInt16(plainMsg, MediaMessageType::StartIndication);
  plainMsg.push_back(0x08);
  plainMsg.push_back(0x03);
  plainMsg.push_back(0x10);
  plainMsg.push_back(0x00);
  sendToHeadunit(channelId, FrameType::Bulk | EncryptionType::Encrypted,
                 plainMsg);
}

void VideoChannelHandler::sendVideoFocusIndication() {
  std::vector<uint8_t> plainMsg;
  pushBackInt16(plainMsg, MediaMessageType::VideoFocusIndication);
  plainMsg.push_back(0x08);
  plainMsg.push_back(0x01);
  plainMsg.push_back(0x10);
  plainMsg.push_back(0x00);
  sendToHeadunit(channelId, FrameType::Bulk | EncryptionType::Encrypted,
                 plainMsg);
}

void VideoChannelHandler::setVideoFocus(bool projected) {
  cout << "VideoChannelHandler: setVideoFocus("
       << (projected ? "projected" : "native") << ")" << endl;
  if (projected) {
    bool wasPaused = videoPaused.exchange(false);
    {
      std::unique_lock<std::mutex> lk(streamMutex);
      // Drop the stale duplicate-detection/cache state so the next raw frame
      // is actually encoded and the repeater cannot replay an old picture.
      haveCachedFrame = false;
      havePrevHash = false;
      if (x264enc) {
        // key-int-max=1 makes x264 emit an IDR on the next encoded frame; the
        // appsink restores it to 10 once that frame has been produced, so the
        // headunit gets an immediate resync point when the display returns.
        keyPending = true;
        g_object_set(x264enc, "key-int-max", 1, NULL);
      }
    }
    (void)wasPaused;
    // Unpause may resume after a long pause in which acks stopped; start
    // from a clean slate so the IDR resync goes out immediately.
    resetSendGate();
    sendStartIndication();
  } else {
    videoPaused = true;
    // Video stops but acks for earlier frames may still trickle in; resetting
    // keeps the counter harmless and any post-pause leftover cannot linger.
    resetSendGate();
  }
}

bool VideoChannelHandler::handleMessageFromHeadunit(const Message &message) {
  if (!channelOpened) {
    ChannelHandler::sendToClient(-1, message.channel,
                                 message.flags & MessageTypeFlags::Specific,
                                 message.content);
    return true;
  }
  if (ChannelHandler::handleMessageFromHeadunit(message))
    return true;
  bool messageHandled = false;
  {
    std::unique_lock<std::mutex> lk(m);
    auto msg = message.content;
    const __u16 *shortView = (const __u16 *)(msg.data());
    auto messageType = be16_to_cpu(shortView[0]);
    if (messageType == MediaMessageType::SetupResponse) {
      gotSetupResponse = true;
      messageHandled = true;
    } else if (messageType == MediaMessageType::VideoFocusIndication) {
      // Payload: 08 <focus_mode> 10 <unrequested>. focus_mode 1 (PROJECTED)
      // and 4 (PROJECTED_NO_INPUT_FOCUS) mean the headunit displays our
      // video; 2 (NATIVE) and 3 (NATIVE_TRANSIENT) mean its own UI is shown
      // and the phone must stop streaming until it regains projected focus.
      uint8_t focusMode = 1;
      if (msg.size() >= 4 && msg[2] == 0x08)
        focusMode = msg[3];
      cout << "VideoChannelHandler: VideoFocusIndication payload=";
      for (size_t i = 0; i < msg.size(); i++)
        printf("%02x", msg[i]);
      cout << " focusMode=" << (int)focusMode << endl;
      setVideoFocus(focusMode == 1 || focusMode == 4);
      messageHandled = true;
    } else if (messageType == MediaMessageType::VideoFocusRequest) {
      sendVideoFocusIndication();
      messageHandled = true;
    } else if (messageType == MediaMessageType::MediaAckIndication) {
      // The only flow control the protocol gives us: the headunit has taken a
      // media frame off the wire, so a send slot opens up (see gateMutex).
      onMediaAck();
      messageHandled = true;
    }
  }
  cv.notify_all();
  return messageHandled;
}

bool VideoChannelHandler::handleMessageFromClient(int clientId,
                                                  uint8_t channelId,
                                                  bool specific,
                                                  const vector<uint8_t> &data) {
  // Video is routed through snowmix
  return false;
}






