// Distributed under GPLv3 only as specified in repository's root LICENSE file

#include "ChannelHandler.h"
#include "ChannelType.h"
#include "Function.h"
#include "Gadget.h"
#include "GpsFeed.h"
#include "Message.h"
#include "enums.h"
#include <boost/signals2.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <openssl/ossl_typ.h>
#include <pcap/pcap.h>
#include <thread>
#include <vector>
#pragma once

class AaCommunicator {
  const Library &lib;
  std::unique_ptr<Gadget> mainGadget;
  std::unique_ptr<Function> ffs_function;
  int ep0fd = -1, ep1fd = -1, ep2fd = -1;

  std::mutex sendQueueMutex;
  std::deque<Message> sendQueue;
  // The headunit link is a USB bulk endpoint with no flow control: when the
  // phone stops draining it the ep1 pump (getMessage) blocks in write() and
  // nothing pops sendQueue. The video channel keeps producing a
  // MediaWithTimestampIndication frame every 33ms, so without a bound the
  // queue grows until RAM is exhausted (the "AAServer eats all memory"
  // symptom). sendQueueBytes tracks the queued payload size so sendMessage
  // can discard stale frames under backpressure.
  std::size_t sendQueueBytes = 0;
  // The headunit drains the video channel at a fraction of the encoder rate
  // (observed ~0.6 Mbps vs a 4 Mbps stream, one frame per MediaAckIndication).
  // The backlog the headunit sits behind is maxSendQueueBytes / drain rate, so
  // an 8 MB cap meant roughly 2 minutes of lag. 1 MB bounds the staleness to
  // a few seconds; sendMessage drops the oldest frames under backpressure so
  // the headunit still always receives the freshest content it can consume.
  static constexpr std::size_t maxSendQueueBytes = 1 * 1024 * 1024;
  int videoChannelNumber = -1;
  bool canDropVideoFrame(std::uint8_t channel, const Message &msg) const;
  // Audio is a real time stream: dropping a packet is audible, so it is only
  // shed once the audio backlog on its own exceeds maxAudioQueueBytes, which
  // bounds the delay instead of the memory. Video frames are always the first
  // thing evicted, they are cheap to lose.
  int audioChannelNumber = -1;
  std::size_t audioQueueBytes = 0;
  std::size_t maxAudioQueueBytes = 0;
  std::size_t droppedAudioPackets = 0;
  bool isAudioMediaPacket(std::uint8_t channel, const Message &msg) const;
  bool canDropAudioPacket(std::uint8_t channel, const Message &msg) const;
  // Empty disables the audio media channel entirely. "monitor" (or any other
  // value) is handed to AudioChannelHandler as the PipeWire tap to read.
  std::string audioSource;
  // When false, per-packet/per-chunk hexdumps and "reassemble finished" spam
  // are suppressed. The video channel alone produced thousands of log lines
  // per second, which contended for CPU in the same path that pumps video.
  bool debugLog = false;
  std::condition_variable sendQueueNotEmpty;

  std::mutex threadsMutex;
  bool threadFinished = false;
  std::vector<std::thread> threads;

  struct ThreadDescriptor {
    int fd;
    std::function<ssize_t(int, void *, size_t)> readFun;
    std::function<ssize_t(int, const void *, size_t)> writeFun;
    std::function<void(const std::exception &ex)> endFun;
    std::function<bool()> checkTerminate;
  };

  void sendMessage(uint8_t channel, uint8_t flags,
                   const std::vector<uint8_t> &buf);
  void sendVersionResponse(__u16 major, __u16 minor);
  void handlePingRequest(const void *buf, size_t nbytes);
  void handleVersionRequest(const void *buf, size_t nbytes);
  void handleSslHandshake(const void *buf, size_t nbytes);
  void sendServiceDiscoveryRequest();
  void handleServiceDiscoveryResponse(const void *buf, size_t nbytes);
  void handleMessageContent(const Message &message);
  ssize_t handleMessage(int fd, const void *buf, size_t nbytes);
  std::vector<uint8_t> decryptMessage(const std::vector<uint8_t> &encryptedMsg);
  ssize_t getMessage(int fd, void *buf, size_t nbytes);
  ssize_t handleEp0Message(int fd, const void *buf, size_t nbytes);
  void threadTerminated(const std::exception &ex);
  static ssize_t readWraper(int fd, void *buf, size_t nbytes);
  static void dataPump(ThreadDescriptor *threadDescriptor);
  void startThread(int fd, std::function<ssize_t(int, void *, size_t)> readFun,
                   std::function<ssize_t(int, const void *, size_t)> writeFun);

  // SSL related
  void initializeSsl();
  void initializeSslContext();
  static int verifyCertificate(int preverify_ok, X509_STORE_CTX *x509_ctx);
  SSL_CTX *ctx = nullptr;
  SSL *ssl = nullptr;
  BIO *readBio = nullptr;
  BIO *writeBio = nullptr;

  ChannelHandler *channelHandlers[UINT8_MAX + 1];
  uint8_t channelTypeToChannelNumber[ChannelType::MaxValue];
  void handleChannelMessage(const Message &message);

  GpsFeed gpsFeed;

  std::mutex m;
  std::condition_variable cv;
  std::vector<uint8_t> serviceDescriptor;

  pcap_t *pd = nullptr;
  pcap_dumper_t *pdumper = nullptr;
  void logMessage(const Message &msg, bool direction);

  // Incoming message reassembly
  bool reassembling = false;
  std::vector<uint8_t> reassemblyBuffer;

public:
  AaCommunicator(const Library &_lib, const std::string &dumpfile,
                 const std::string &gpsLink,
                 const std::string &geoclueSocket,
                 const std::string &audioSource = "",
                 const std::string &gpsCsvLog = "");
  void setup(const Udc &udc);
  void setDebugLog(bool enabled) { debugLog = enabled; }
  boost::signals2::signal<void(const std::exception &ex)> error;
  boost::signals2::signal<void(int clientId, uint8_t channelNumber,
                               bool specific, std::vector<uint8_t> data)>
      gotMessage;
  uint8_t getChannelNumberByChannelType(ChannelType ct);
  void sendToChannel(int clientId, uint8_t channelNumber, bool specific,
                     const std::vector<uint8_t> &data);
  void disconnected(int clientId);
  std::vector<uint8_t> getServiceDescriptor();

  ~AaCommunicator();
};
