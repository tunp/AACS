// Distributed under GPLv3 only as specified in repository's root LICENSE file

#include "AudioChannelHandler.h"
#include "enums.h"
#include "utils.h"
#include <algorithm>
#include <iostream>

using namespace std;

// The setup/start payloads of a media channel carry the stream type in the
// second byte; for the audio channel that is MediaStreamType::Audio (video
// uses 0x03).
static const uint8_t mediaStreamTypeAudio = 0x01;

AudioChannelHandler::AudioChannelHandler(uint8_t channelId,
                                         const AudioFormat &_format,
                                         const std::string &_source)
    : ChannelHandler(channelId), format(_format), source(_source) {
  if (format.sampleRate == 0)
    format.sampleRate = 48000;
  if (format.bitsPerSample == 0)
    format.bitsPerSample = 16;
  if (format.channelCount == 0)
    format.channelCount = 2;
  auto bytesPerFrame = format.channelCount * (format.bitsPerSample / 8);
  chunkBytes = static_cast<size_t>(format.sampleRate / 50) * bytesPerFrame;
  chunkBytes = max<size_t>(chunkBytes, 1);
  pending.reserve(chunkBytes + 8192);
  silenceChunk.assign(chunkBytes, 0);
  cout << "AudioChannelHandler: " << (int)channelId << " "
       << format.sampleRate << "Hz " << format.bitsPerSample << "bit "
       << format.channelCount << "ch, " << chunkBytes << " bytes per packet, "
       << "source " << (source.empty() ? "monitor" : source.c_str()) << endl;
  createPipeline();
  watchdogStop = false;
  watchdogThread = thread(watchdogLoop, this);
  pacerStop = false;
  pacerThread = thread(pacerLoop, this);
  setupStop = false;
  setupThread = thread(setupLoop, this);
}

AudioChannelHandler::~AudioChannelHandler() {
  watchdogStop = true;
  setupStop = true;
  pacerStop = true;
  if (watchdogThread.joinable())
    watchdogThread.join();
  if (pacerThread.joinable())
    pacerThread.join();
  if (setupThread.joinable())
    setupThread.join();
  if (pipeline) {
    auto bus = gst_element_get_bus(pipeline);
    gst_bus_remove_signal_watch(bus);
    gst_object_unref(bus);
    gst_element_set_state(pipeline, GST_STATE_NULL);
    gst_object_unref(pipeline);
    pipeline = nullptr;
  }
}

void AudioChannelHandler::error_cb(GstBus *bus, GstMessage *msg,
                                   AudioChannelHandler *_this) {
  GError *err = NULL;
  gchar *debug = NULL;
  gst_message_parse_error(msg, &err, &debug);
  cout << "AudioChannelHandler: pipeline error: "
       << (err ? err->message : "?") << endl;
  if (err)
    g_error_free(err);
  g_free(debug);
}

void AudioChannelHandler::createPipeline() {
  if (pipeline)
    return;
  // pipewiresrc lives in the gst-pipewire plugin. It is absent when PipeWire
  // is not installed, and creating the node fails while the daemon is still
  // starting; watchdogLoop retries in both cases.
  auto src = gst_element_factory_make("pipewiresrc", "audio_src");
  if (!src) {
    cout << "AudioChannelHandler: pipewiresrc not available, retrying"
         << endl;
    return;
  }
  auto queue = gst_element_factory_make("queue", "audio_queue");
  auto resample = gst_element_factory_make("audioresample", "audio_resample");
  auto convert = gst_element_factory_make("audioconvert", "audio_convert");
  auto capsfilter = gst_element_factory_make("capsfilter", "audio_capsfilter");
  auto appSink = gst_element_factory_make("appsink", "audio_appsink");
  if (!queue || !resample || !convert || !capsfilter || !appSink) {
    cout << "AudioChannelHandler: missing audio elements, retrying" << endl;
    gst_object_unref(src);
    for (auto e : {queue, resample, convert, capsfilter, appSink})
      if (e)
        gst_object_unref(e);
    return;
  }

  pipeline = gst_pipeline_new("audio-pipeline");
  g_object_set(src, "client-name", "AAServer-audio", NULL);
  g_object_set(src, "do-timestamp", TRUE, NULL);
  if (!source.empty() && source != "monitor")
    g_object_set(src, "target-object", source.c_str(), NULL);
  // A Stream/Input node is a monitor: PipeWire links it to the monitor ports
  // of the sink, which is where everything played on the desktop shows up.
  auto props = gst_structure_new_empty("client-properties");
  gst_structure_set(props, "media.class", G_TYPE_STRING, "Stream/Input/Audio",
                    "media.type", G_TYPE_STRING, "Audio", NULL);
  g_object_set(src, "client-properties", props, NULL);
  gst_structure_free(props);

  // The headunit wants raw S16LE at exactly the rate and channel count it
  // advertised in its service descriptor.
  auto caps = gst_caps_new_simple(
      "audio/x-raw", "format", G_TYPE_STRING, "S16LE", "layout", G_TYPE_STRING,
      "interleaved", "rate", G_TYPE_INT, (int)format.sampleRate, "channels",
      G_TYPE_INT, (int)format.channelCount, NULL);
  g_object_set(capsfilter, "caps", caps, NULL);
  // newSample only queues the chunk, so the queue never really backs up, but
  // keep it bounded in case the headunit handshake blocks the streaming
  // thread.
  g_object_set(queue, "leaky", 2 /* downstream */, "max-size-buffers", 50,
               "max-size-time", (guint64)(200 * GST_MSECOND), NULL);
  g_object_set(appSink, "emit-signals", TRUE, "sync", FALSE, NULL);
  g_signal_connect(appSink, "new-sample", G_CALLBACK(new_sample), this);

  gst_bin_add_many(GST_BIN(pipeline), src, queue, resample, convert, capsfilter,
                   appSink, NULL);
  GSTCHECK(gst_element_link_many(src, queue, resample, convert, capsfilter,
                                 appSink, NULL));
  gst_caps_unref(caps);

  auto bus = gst_element_get_bus(pipeline);
  gst_bus_add_signal_watch(bus);
  g_signal_connect(G_OBJECT(bus), "message::error", (GCallback)error_cb, this);
  gst_object_unref(bus);

  gst_element_set_state(pipeline, GST_STATE_PLAYING);
  lastBufferMs = g_get_monotonic_time() / 1000;
  nodeDelivered = false;
  cout << "AudioChannelHandler: audio pipeline started" << endl;
}

void AudioChannelHandler::restartPipeline() {
  if (!pipeline)
    return;
  auto bus = gst_element_get_bus(pipeline);
  gst_bus_remove_signal_watch(bus);
  gst_object_unref(bus);
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
  pipeline = nullptr;
  {
    lock_guard<mutex> lk(pendingMutex);
    pending.clear();
  }
  cout << "AudioChannelHandler: restarting audio pipeline" << endl;
  createPipeline();
}

void AudioChannelHandler::watchdogLoop(AudioChannelHandler *_this) {
  int notPlaying = 0;
  while (!_this->watchdogStop.load()) {
    this_thread::sleep_for(chrono::seconds(1));
    if (!_this->pipeline) {
      // PipeWire or the plugin was not usable when the channel was set up.
      _this->createPipeline();
      continue;
    }
    GstState state, pending;
    gst_element_get_state(_this->pipeline, &state, &pending, 0);
    auto silentMs = g_get_monotonic_time() / 1000 - _this->lastBufferMs.load();
    // A monitor that died on its own keeps reporting PLAYING while handing
    // over nothing at all - reproducible here, and no amount of waiting brings
    // it back, so rebuild the node once no buffer showed up for a while.
    auto timeout = stallTimeoutMs;
    if (!_this->nodeDelivered.load()) {
      // This node never produced a single buffer, so the source itself is
      // most likely unavailable. Back off instead of rebuilding every few
      // seconds for the whole session.
      timeout <<= min(_this->stallStreak.load(), 3);
      timeout = min(timeout, maxStallTimeoutMs);
    }
    if (silentMs > timeout) {
      cout << "AudioChannelHandler: no audio for " << (silentMs / 1000)
           << "s, rebuilding the tap" << endl;
      if (!_this->nodeDelivered.load())
        _this->stallStreak++;
      notPlaying = 0;
      _this->restartPipeline();
      continue;
    }
    // Not PLAYING also means the tap is gone, but a live source that merely
    // carries no audio stays PLAYING. Require two consecutive samples so a
    // transient negotiation pause does not rebuild the node.
    if (state == GST_STATE_PLAYING) {
      notPlaying = 0;
      continue;
    }
    if (++notPlaying < 2)
      continue;
    notPlaying = 0;
    _this->restartPipeline();
  }
}

void AudioChannelHandler::setupLoop(AudioChannelHandler *_this) {
  // The channel handshake must never run on the GStreamer streaming thread.
  // pipewiresrc is a live source: a streaming thread that stops pulling to
  // wait for the headunit stalls the tap badly (measured: after a 5 s wait
  // inside new-sample the next buffer only arrived 10 s later, so the audio
  // arrived in unusable bursts). Do it here instead, and only once the tap
  // actually exists so a headunit channel is not opened for a source that
  // could not be created.
  while (!_this->setupStop.load()) {
    if (!_this->pipeline) {
      this_thread::sleep_for(chrono::milliseconds(200));
      continue;
    }
    _this->openChannel();
    if (_this->streaming.load())
      return;
    cout << "AudioChannelHandler: retrying channel handshake" << endl;
    this_thread::sleep_for(chrono::milliseconds(setupRetryMs));
  }
}

GstFlowReturn AudioChannelHandler::new_sample(GstElement *sink,
                                              AudioChannelHandler *_this) {
  GstSample *sample = nullptr;
  g_signal_emit_by_name(sink, "pull-sample", &sample);
  if (!sample)
    return GST_FLOW_ERROR;
  auto buffer = gst_sample_get_buffer(sample);
  _this->lastBufferMs = g_get_monotonic_time() / 1000;
  _this->nodeDelivered = true;
  _this->stallStreak = 0;
  GstMapInfo map;
  if (gst_buffer_map(buffer, &map, GST_MAP_READ)) {
    _this->emitAudio(map.data, map.size);
    gst_buffer_unmap(buffer, &map);
  }
  gst_sample_unref(sample);
  return GST_FLOW_OK;
}

// Copies the tap's audio into the re-chunk buffer. The pacer, not this path,
// decides when a chunk actually leaves for the headunit, so a burst of tap
// buffers cannot arrive as a burst on the channel.
void AudioChannelHandler::emitAudio(const uint8_t *data, size_t size) {
  if (size == 0)
    return;
  lock_guard<mutex> lk(pendingMutex);
  pending.insert(pending.end(), data, data + size);
  // Keep at most ~100 ms of backlog; anything older is already late.
  const size_t maxPending = chunkBytes * 5;
  if (pending.size() > maxPending)
    pending.erase(pending.begin(), pending.end() - maxPending);
}

void AudioChannelHandler::pacerLoop(AudioChannelHandler *_this) {
  const auto interval = chrono::milliseconds(chunkMs);
  auto next = chrono::steady_clock::now() + interval;
  vector<uint8_t> chunk;
  while (!_this->pacerStop.load()) {
    auto now = chrono::steady_clock::now();
    if (now < next) {
      this_thread::sleep_for(chrono::milliseconds(2));
      continue;
    }
    next += interval;
    // If we fell behind (scheduling hiccup, suspend), skip the backlog and
    // resync to wall clock rather than emitting a catch-up burst.
    if (next < now)
      next = now + interval;
    if (!_this->streaming.load())
      continue;
    {
      lock_guard<mutex> lk(_this->pendingMutex);
      if (_this->pending.size() >= _this->chunkBytes) {
        chunk.assign(_this->pending.begin(),
                     _this->pending.begin() + _this->chunkBytes);
        _this->pending.erase(_this->pending.begin(),
                             _this->pending.begin() + _this->chunkBytes);
      } else {
        chunk = _this->silenceChunk;
      }
    }
    vector<uint8_t> msg;
    pushBackInt16(msg, MediaMessageType::MediaWithTimestampIndication);
    // As on the video channel the source clock is unusable (PipeWire's PTS is
    // offset from this host's monotonic clock by an arbitrary amount, and the
    // headunit then schedules the audio far in the future), so send our own
    // monotonic clock while keeping the value monotonic across stalls.
    auto pts = g_get_monotonic_time();
    if (pts > _this->lastPts)
      _this->lastPts = pts;
    pushBackInt64(msg, _this->lastPts);
    copy(chunk.begin(), chunk.end(), back_inserter(msg));
    _this->sendToHeadunit(_this->channelId,
                          EncryptionType::Encrypted | FrameType::Bulk, msg);
  }
}

void AudioChannelHandler::sendSetupRequest() {
  vector<uint8_t> plainMsg;
  pushBackInt16(plainMsg, MediaMessageType::SetupRequest);
  plainMsg.push_back(0x08);
  plainMsg.push_back(mediaStreamTypeAudio);
  sendToHeadunit(channelId, FrameType::Bulk | EncryptionType::Encrypted,
                 plainMsg);
}

void AudioChannelHandler::sendStartIndication() {
  vector<uint8_t> plainMsg;
  pushBackInt16(plainMsg, MediaMessageType::StartIndication);
  plainMsg.push_back(0x08);
  plainMsg.push_back(mediaStreamTypeAudio);
  plainMsg.push_back(0x10);
  plainMsg.push_back(0x00);
  sendToHeadunit(channelId, FrameType::Bulk | EncryptionType::Encrypted,
                 plainMsg);
}

bool AudioChannelHandler::expectSetupResponse() {
  std::unique_lock<std::mutex> lk(m);
  return cv.wait_for(lk, std::chrono::seconds(5),
                     [=] { return gotSetupResponse; });
}

void AudioChannelHandler::openChannel() {
  ChannelHandler::openChannel();
  {
    lock_guard<mutex> lk(m);
    gotSetupResponse = false;
  }
  sendSetupRequest();
  if (!expectSetupResponse()) {
    cout << "AudioChannelHandler: setup response timeout" << endl;
    return;
  }
  // No AudioFocusRequest here. That message only travels headunit -> phone (a
  // headunit that wants the speakers sends it and AaCommunicator grants it);
  // sending it the other way makes the phone answer with an unhandled 0xff
  // message, which AaCommunicator treats as fatal and tears the session down.
  // The headunit does not need it - it starts playing the stream on its own.
  sendStartIndication();
  {
    lock_guard<mutex> lk(m);
    streaming = true;
  }
  cout << "AudioChannelHandler: channel open, streaming to headunit" << endl;
}
bool AudioChannelHandler::handleMessageFromHeadunit(const Message &message) {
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
    } else if (messageType == MediaMessageType::MediaAckIndication) {
      // The headunit acks every media packet it consumed.
      messageHandled = true;
    } else {
      // AaCommunicator throws for a channel message nobody handled, which
      // kills the whole session. The audio channel's message set is not fully
      // known, so log and relay instead of tearing AAServer down.
      cout << "AudioChannelHandler: unhandled message type 0x" << std::hex
           << (int)messageType << std::dec << " on audio channel" << endl;
      ChannelHandler::sendToClient(-1, message.channel,
                                   message.flags & MessageTypeFlags::Specific,
                                   message.content);
      messageHandled = true;
    }
  }
  cv.notify_all();
  return messageHandled;
}

bool AudioChannelHandler::handleMessageFromClient(int clientId,
                                                  uint8_t channelId,
                                                  bool specific,
                                                  const vector<uint8_t> &data) {
  // Audio comes from the local PipeWire sink, not from a socket client.
  return false;
}

void AudioChannelHandler::disconnected(int clientId) {}
