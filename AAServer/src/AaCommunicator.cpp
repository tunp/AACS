// Distributed under GPLv3 only as specified in repository's root LICENSE file

#include "AaCommunicator.h"
#include "AudioChannelHandler.h"
#include "AudioType.pb.h"
#include "Channel.pb.h"
#include "ChannelOpenRequest.pb.h"
#include "Configuration.h"
#include "DefaultChannelHandler.h"
#include "FfsFunction.h"
#include "InputChannelHandler.h"
#include "MediaStreamType.pb.h"
#include "Message.h"
#include "PingRequest.pb.h"
#include "PingResponse.pb.h"
#include "SensorChannelHandler.h"
#include "ServiceDiscoveryRequest.pb.h"
#include "ServiceDiscoveryResponse.pb.h"
#include "Udc.h"
#include "VideoChannelHandler.h"
#include "descriptors.h"
#include "utils.h"
#include <boost/filesystem.hpp>
#include <boost/signals2.hpp>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <fstream>
#include <fmt/core.h>
#include <iostream>
#include <linux/usb/functionfs.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <pcap/pcap.h>
#include <stdexcept>

#define CRT_FILE "android_auto.crt"
#define PRIVKEY_FILE "android_auto.key"
#define DHPARAM_FILE "dhparam.pem"

using namespace std;
using namespace boost::filesystem;
using namespace tag::aas;

void AaCommunicator::logMessage(const Message &msg, bool direction) {
  if (!pdumper)
    return;
  int pktSize = 8 + msg.content.size();
  uint8_t buffer[pktSize];
  buffer[0] = 0;
  buffer[1] = 0;
  buffer[2] = 0;
  buffer[3] = 0;
  buffer[4] = msg.channel;
  buffer[5] = msg.flags;
  buffer[6] = direction ? 1 : 0;
  buffer[7] = 0;
  copy(msg.content.begin(), msg.content.end(), buffer + 8);
  struct pcap_pkthdr packet_header;
  gettimeofday(&packet_header.ts, NULL);
  packet_header.caplen = pktSize;
  packet_header.len = pktSize;
  pcap_dump((unsigned char *)pdumper, &packet_header, buffer);
}

void AaCommunicator::sendMessage(uint8_t channel, uint8_t flags,
                                 const std::vector<uint8_t> &buf) {
  Message msg;
  msg.channel = channel;
  msg.flags = flags;
  msg.content = buf;
  logMessage(msg, true);
  {
    std::unique_lock<std::mutex> lk(sendQueueMutex);
    // Drop the oldest fully-unsent video frame(s) when the headunit link is
    // backed up: the USB bulk endpoint has no flow control and its pump
    // blocks in write() while the phone is not draining, so the video
    // producer would otherwise grow sendQueue without bound (OOM). The
    // message currently being chunked (offset != 0) is never dropped, and
    // control traffic is always kept. Dropped frames cost at most one
    // keyframe interval (key-int-max=25) of artefacts on the headunit.
    while (sendQueueBytes + msg.content.size() > maxSendQueueBytes) {
      auto victim = sendQueue.end();
      for (auto it = sendQueue.begin(); it != sendQueue.end(); ++it) {
        if (canDropVideoFrame(it->channel, *it)) {
          victim = it;
          break;
        }
      }
      if (victim == sendQueue.end()) {
        // No stale video frame left to evict, so the link is wedged. Audio is
        // only shed once its own backlog is over budget, because dropping a
        // packet is audible and a bounded delay is the lesser evil.
        for (auto it = sendQueue.begin(); it != sendQueue.end(); ++it) {
          if (audioQueueBytes > maxAudioQueueBytes &&
              canDropAudioPacket(it->channel, *it)) {
            victim = it;
            break;
          }
        }
      }
      if (victim == sendQueue.end())
        break;
      sendQueueBytes -= victim->content.size();
      if (isAudioMediaPacket(victim->channel, *victim))
        audioQueueBytes -= victim->content.size();
      sendQueue.erase(victim);
    }
    if (sendQueueBytes + msg.content.size() > maxSendQueueBytes &&
        canDropVideoFrame(channel, msg)) {
      // Link stalled and no stale frame left to evict: drop this frame too
      // instead of growing past the cap.
      return;
    }
    if (canDropAudioPacket(channel, msg) &&
        audioQueueBytes + msg.content.size() > maxAudioQueueBytes) {
      // The headunit is not draining the audio channel at all. Queueing more
      // would only grow the delay without bound.
      if (++droppedAudioPackets % 100 == 0)
        cout << "AaCommunicator: dropped " << droppedAudioPackets
             << " audio packets, headunit is not consuming the audio channel"
             << endl;
      return;
    }
    if (isAudioMediaPacket(channel, msg))
      audioQueueBytes += msg.content.size();
    sendQueueBytes += msg.content.size();
    sendQueue.push_back(msg);
  }
  sendQueueNotEmpty.notify_all();
}

bool AaCommunicator::isAudioMediaPacket(uint8_t channel,
                                        const Message &msg) const {
  if (audioChannelNumber < 0 ||
      channel != static_cast<uint8_t>(audioChannelNumber))
    return false;
  if (msg.content.size() < 2)
    return false;
  uint16_t mediaType = (static_cast<uint16_t>(msg.content[0]) << 8) |
                       static_cast<uint16_t>(msg.content[1]);
  return mediaType ==
             static_cast<uint16_t>(MediaMessageType::MediaWithTimestampIndication) ||
         mediaType == static_cast<uint16_t>(MediaMessageType::MediaIndication);
}

bool AaCommunicator::canDropAudioPacket(uint8_t channel,
                                        const Message &msg) const {
  // Do not touch a packet whose first chunk is already on the wire, same as
  // for video frames.
  if (msg.offset != 0)
    return false;
  return isAudioMediaPacket(channel, msg);
}

bool AaCommunicator::canDropVideoFrame(uint8_t channel,
                                       const Message &msg) const {
  if (videoChannelNumber < 0 ||
      channel != static_cast<uint8_t>(videoChannelNumber))
    return false;
  // Do not touch a frame whose first chunk is already on the wire (or from
  // which earlier chunks were already sent): getMessage advances offset as
  // it splits a frame into <=2000 byte chunks.
  if (msg.offset != 0)
    return false;
  // Only actual media payloads may be discarded. SetupRequest, StartIndication,
  // VideoFocusIndication and MediaAckIndication all travel on the same video
  // channel; dropping one of those breaks the handshake and the headunit then
  // reports "phone does not react".
  if (msg.content.size() < 2)
    return false;
  uint16_t mediaType = (static_cast<uint16_t>(msg.content[0]) << 8) |
                       static_cast<uint16_t>(msg.content[1]);
  return mediaType ==
             static_cast<uint16_t>(MediaMessageType::MediaWithTimestampIndication) ||
         mediaType == static_cast<uint16_t>(MediaMessageType::MediaIndication);
}

void AaCommunicator::sendVersionResponse(__u16 major, __u16 minor) {
  std::vector<uint8_t> msg;
  pushBackInt16(msg, MessageType::VersionResponse);
  pushBackInt16(msg, major);
  pushBackInt16(msg, minor);
  // 0 => version match
  pushBackInt16(msg, 0);
  sendMessage(0, EncryptionType::Plain | FrameType::Bulk, msg);
}

void AaCommunicator::handleVersionRequest(const void *buf, size_t nbytes) {
  const __u16 *shortView = (const __u16 *)buf;
  auto versionMajor = be16_to_cpu(shortView[0]);
  auto versionMinor = be16_to_cpu(shortView[1]);
  if (versionMajor == 1)
    sendVersionResponse(1, 7);
  else
    throw std::runtime_error("unsupported version");
}

void AaCommunicator::sendServiceDiscoveryRequest() {
  class ServiceDiscoveryRequest sdr;
  sdr.set_device_name("AAServer");
  sdr.set_device_brand("TAG");
  auto *si = sdr.mutable_session_info();
  si->set_session_uuid("aabbccdd-1234-5678-9abc-def012345678");
  auto msgString = sdr.SerializeAsString();
  std::vector<uint8_t> plainMsg;
  pushBackInt16(plainMsg, MessageType::ServiceDiscoveryRequest);
  std::copy(msgString.begin(), msgString.end(), std::back_inserter(plainMsg));
  std::cout << "Sending ServiceDiscoveryRequest, size=" << plainMsg.size()
            << std::endl;
  std::cout << "  plaintext bytes:";
  for (size_t i = 0; i < plainMsg.size(); i++) {
    if (i % 16 == 0) std::cout << std::endl << "    ";
    printf("%02x ", plainMsg[i]);
  }
  std::cout << std::endl;
  std::cout << "  device_name=\"" << sdr.device_name()
            << "\" device_brand=\"" << sdr.device_brand() << "\"" << std::endl;
  sendMessage(0, EncryptionType::Encrypted | FrameType::Bulk, plainMsg);
}

// The headunit advertises several audio media channels: Speech (navigation
// prompts, 16 kHz mono) and Media (48 kHz stereo, what a player streams). Only
// the Media one carries desktop audio, so leave Speech to the default relay.
static bool isPlayableAudioChannel(const tag::aas::MediaChannel &mediaChannel) {
  return !mediaChannel.has_audio_type() ||
         mediaChannel.audio_type() ==
             tag::aas::AudioType_Enum::AudioType_Enum_Media;
}

void AaCommunicator::handleServiceDiscoveryResponse(const void *buf,
                                                    size_t nbytes) {
  serviceDescriptor = vector<uint8_t>((uint8_t *)buf, (uint8_t *)buf + nbytes);
  class tag::aas::ServiceDiscoveryResponse sdr;
  sdr.ParseFromArray(buf, nbytes);
  std::cout << sdr.DebugString() << std::endl;
  for (auto ch : sdr.channels()) {
    if (ch.has_media_channel() &&
        ch.media_channel().media_type() ==
            MediaStreamType_Enum::MediaStreamType_Enum_Video) {
      channelTypeToChannelNumber[ChannelType::Video] = ch.channel_id();
      videoChannelNumber = ch.channel_id();
      channelHandlers[ch.channel_id()] =
          new VideoChannelHandler(ch.channel_id());
    } else if (ch.has_media_channel() &&
               ch.media_channel().media_type() ==
                   MediaStreamType_Enum::MediaStreamType_Enum_Audio &&
               isPlayableAudioChannel(ch.media_channel())) {
      if (!audioSource.empty()) {
        // The headunit offers the audio we play on its own media channel (the
        // Speech one is for navigation prompts and has a different rate), and
        // only when --audio asked for it: without the flag the channel stays
        // the DefaultChannelHandler relay it has always been.
        // AudioFormat carries the defaults for fields the headunit left
        // unset, and maxAudioQueueBytes below is derived from it, so only
        // overwrite what the descriptor actually specifies - a zero here
        // would mean a zero byte budget and drop every audio packet.
        AudioChannelHandler::AudioFormat format;
        if (ch.media_channel().audio_configs_size() > 0) {
          auto &cfg = ch.media_channel().audio_configs(0);
          if (cfg.sample_rate() > 0)
            format.sampleRate = cfg.sample_rate();
          if (cfg.bits_per_sample() > 0)
            format.bitsPerSample = cfg.bits_per_sample();
          if (cfg.channel_count() > 0)
            format.channelCount = cfg.channel_count();
        }
        channelTypeToChannelNumber[ChannelType::Audio] = ch.channel_id();
        audioChannelNumber = ch.channel_id();
        // Half a second of audio is the most the headunit may fall behind
        // before the backlog is trimmed; see sendMessage.
        maxAudioQueueBytes =
            static_cast<std::size_t>(format.sampleRate) * format.channelCount *
            (format.bitsPerSample / 8) / 2;
        auto audioHandler = new AudioChannelHandler(ch.channel_id(), format,
                                                    audioSource);
        audioHandler->sendToClient.connect(
            [this](int clientId, uint8_t channelNumber, bool specific,
                   std::vector<uint8_t> data) {
              gotMessage(clientId, channelNumber, specific, data);
            });
        audioHandler->sendToHeadunit.connect(
            [this](uint8_t channelNumber, uint8_t flags,
                   std::vector<uint8_t> data) {
              sendMessage(channelNumber, flags, data);
            });
        channelHandlers[ch.channel_id()] = audioHandler;
      } else {
        channelHandlers[ch.channel_id()] =
            new DefaultChannelHandler(ch.channel_id());
      }
    } else if (ch.has_input_channel()) {
      channelTypeToChannelNumber[ChannelType::Input] = ch.channel_id();
      auto available_buttons = ch.input_channel().available_buttons();
      channelHandlers[ch.channel_id()] =
          new InputChannelHandler(ch.channel_id(), {available_buttons.begin(),
                                                    available_buttons.end()});
    } else if (ch.has_sensor_channel()) {
      channelTypeToChannelNumber[ChannelType::Sensor] = ch.channel_id();
      auto sensorChannelHandler =
          new SensorChannelHandler(ch.channel_id(), gpsFeed);
      channelHandlers[ch.channel_id()] = sensorChannelHandler;
      sensorChannelHandler->start();
    } else {
      channelHandlers[ch.channel_id()] =
          new DefaultChannelHandler(ch.channel_id());
    }
    channelHandlers[ch.channel_id()]->sendToClient.connect(
        [this](int clientId, uint8_t channelNumber, bool specific,
               std::vector<uint8_t> data) {
          gotMessage(clientId, channelNumber, specific, data);
        });
    channelHandlers[ch.channel_id()]->sendToHeadunit.connect(
        [this](uint8_t channelNumber, uint8_t flags,
               std::vector<uint8_t> data) {
          sendMessage(channelNumber, flags, data);
        });
  }
}

uint8_t AaCommunicator::getChannelNumberByChannelType(ChannelType ct) {
  auto channelId = channelTypeToChannelNumber[ct];
  if (channelId < 0) {
    throw runtime_error("Invalid channelId");
  }
  return channelId;
}

void AaCommunicator::handleChannelMessage(const Message &message) {
  auto msg = message.content;
  const __u16 *shortView = (const __u16 *)(msg.data());
  auto messageType = be16_to_cpu(shortView[0]);
  {
    std::unique_lock<std::mutex> lk(m);
    if (message.channel != 0) {
      auto handled =
          this->channelHandlers[message.channel]->handleMessageFromHeadunit(
              message);
      if (!handled) {
        throw aa_runtime_error(
            fmt::format("Unknown packet on channel {0} with message type {1}",
                        to_string(message.channel), to_string(messageType)));
      }
    } else {
      gotMessage(-1, message.channel,
                 message.flags & MessageTypeFlags::Specific, msg);
    }
  }
  cv.notify_all();
}

void AaCommunicator::sendToChannel(int clientId, uint8_t channelNumber,
                                   bool specific, const vector<uint8_t> &data) {
  if (channelHandlers[channelNumber] == nullptr) {
    throw std::runtime_error("No handler for channel " +
                             to_string(channelNumber));
  }
  channelHandlers[channelNumber]->handleMessageFromClient(
      clientId, channelNumber, specific, data);
}

void AaCommunicator::disconnected(int clientId) {
  for (auto ch : channelHandlers) {
    if (ch)
      ch->disconnected(clientId);
  }
}

std::vector<uint8_t> AaCommunicator::getServiceDescriptor() {
  return serviceDescriptor;
}

std::vector<uint8_t>
AaCommunicator::decryptMessage(const std::vector<uint8_t> &encryptedMsg) {
  ERR_clear_error();

  if (debugLog) {
    std::cout << "decryptMessage: " << encryptedMsg.size()
              << " bytes of ciphertext" << std::endl;
    std::cout << "  ciphertext:";
    for (size_t i = 0; i < encryptedMsg.size(); i++) {
      if (i % 16 == 0) std::cout << std::endl << "    ";
      printf("%02x ", encryptedMsg[i]);
    }
    std::cout << std::endl;
  }

  if (encryptedMsg.size() < 5) {
    std::cout << "  WARNING: ciphertext too small for TLS record (need >=5 bytes)" << std::endl;
  }

  auto bytesWritten =
      BIO_write(readBio, encryptedMsg.data(), encryptedMsg.size());
  if (bytesWritten < 0) {
    throw std::runtime_error("BIO_write failed");
  }
  const int plainBufSize = 100 * 1024;
  char plainBuf[plainBufSize];
  auto ret = SSL_read(ssl, plainBuf, plainBufSize);
  if (ret < 0) {
    auto err = SSL_get_error(ssl, ret);
    ERR_print_errors_fp(stdout);
    auto message = "SSL_read failed: ret=" + std::to_string(ret);
    message += " ssl_err=" + std::to_string(err);
    message += " cipher_len=" + std::to_string(encryptedMsg.size());
    message += " bio_written=" + std::to_string(bytesWritten);
    const char *errName = "UNKNOWN";
    switch (err) {
      case SSL_ERROR_NONE: errName = "SSL_ERROR_NONE"; break;
      case SSL_ERROR_SSL: errName = "SSL_ERROR_SSL"; break;
      case SSL_ERROR_WANT_READ: errName = "SSL_ERROR_WANT_READ"; break;
      case SSL_ERROR_WANT_WRITE: errName = "SSL_ERROR_WANT_WRITE"; break;
      case SSL_ERROR_SYSCALL: errName = "SSL_ERROR_SYSCALL"; break;
      case SSL_ERROR_ZERO_RETURN: errName = "SSL_ERROR_ZERO_RETURN"; break;
    }
    message += " err_name=" + std::string(errName);
    if (err == SSL_ERROR_SSL) {
      unsigned long oerr = ERR_get_error();
      if (oerr) {
        message += " ossl_err=" + std::string(ERR_error_string(oerr, NULL));
      }
    }
    if (err == SSL_ERROR_SYSCALL) {
      message += " errno=" + std::to_string(errno);
    }
    throw std::runtime_error(message);
  }
  if (debugLog) {
    std::cout << "decryptMessage: decrypted " << ret
              << " bytes of plaintext" << std::endl;
  }
  return std::vector<uint8_t>(plainBuf, plainBuf + ret);
}

void AaCommunicator::handleMessageContent(const Message &message) {
  logMessage(message, false);
  auto msg = message.content;
  const __u16 *shortView = (const __u16 *)msg.data();
  MessageType messageType = (MessageType)be16_to_cpu(shortView[0]);
  std::cout << "handleMessageContent: ch=" << (int)message.channel
            << " msg_type=0x" << std::hex << (int)messageType << std::dec
            << " content_len=" << msg.size() << std::endl;
  if (debugLog && msg.size() >= 4) {
    std::cout << "  content:";
    for (size_t i = 0; i < msg.size() && i < 64; i++) {
      if (i % 16 == 0) std::cout << std::endl << "    ";
      printf("%02x ", msg[i]);
    }
    std::cout << std::endl;
  }
  if (message.channel != 0) {
    handleChannelMessage(message);
  } else if (messageType == MessageType::AudioFocusResponse) {
    // The answer to the AudioFocusRequest the audio media channel sends on
    // the control channel before it starts streaming. Streaming does not wait
    // for it (a headunit that ignores the request still plays the stream), so
    // this is informational only; the relay to the local socket clients is
    // unchanged.
    cout << "got audio focus response (len=" << msg.size() << ")" << endl;
    handleChannelMessage(message);
  } else if (messageType == MessageType::AudioFocusRequest) {
    // The headunit is asking us for audio focus (it wants to play something
    // itself). Granting it is all that is required; we do not tear our own
    // stream down, the headunit decides what is audible.
    cout << "got audio focus request, granting" << endl;
    std::vector<uint8_t> plainMsg;
    pushBackInt16(plainMsg, MessageType::AudioFocusResponse);
    sendMessage(0, EncryptionType::Encrypted | FrameType::Bulk, plainMsg);
  } else if (messageType == MessageType::VoiceSessionRequest) {
    // The headunit started a voice session. There is no voice backend on this
    // side, so just note it instead of falling through to the throw below
    // (which would tear down the whole session).
    cout << "got voice session request, ignoring" << endl;
  } else if (messageType == MessageType::NavigationFocusResponse) {
    handleChannelMessage(message);
  } else if (messageType == MessageType::VersionRequest) {
    cout << "got version request" << endl;
    handleVersionRequest(shortView + 1, msg.size() - sizeof(__u16));
    cout << "version negotiation ok" << endl;
  } else if (messageType == MessageType::SslHandshake) {
    handleSslHandshake(shortView + 1, msg.size() - sizeof(__u16));
  } else if (messageType == MessageType::AuthComplete) {
    cout << "auth complete" << endl;
    sendServiceDiscoveryRequest();
  } else if (messageType == MessageType::ServiceDiscoveryResponse) {
    cout << "got service discovery response" << endl;
    handleServiceDiscoveryResponse(shortView + 1, msg.size() - sizeof(__u16));
  } else if (messageType == MessageType::PingRequest) {
    cout << "got ping request" << endl;
    handlePingRequest(shortView + 1, msg.size() - sizeof(__u16));
  } else {
    throw std::runtime_error("Unhandled message type: " +
                             std::to_string(messageType));
  }
}

void AaCommunicator::handlePingRequest(const void *buf, size_t nbytes) {
  class tag::aas::PingRequest preq;
  preq.ParseFromArray(buf, nbytes);
  std::cout << preq.DebugString() << std::endl;

  tag::aas::PingResponse presp;
  presp.set_timestamp(preq.timestamp());
  int bufSize = presp.ByteSize();
  uint8_t buffer[bufSize];
  if (!presp.SerializeToArray(buffer, bufSize))
    throw aa_runtime_error("presp.SerializeToArray failed");

  std::vector<uint8_t> plainMsg;
  pushBackInt16(plainMsg, MessageType::PingResponse);
  copy(buffer, buffer + bufSize, std::back_inserter(plainMsg));
  sendMessage(0, EncryptionType::Encrypted | FrameType::Bulk, plainMsg);
}

void AaCommunicator::handleSslHandshake(const void *buf, size_t nbytes) {
  std::cout << "handleSslHandshake: received " << nbytes << " bytes" << std::endl;
  std::cout << "  handshake data:";
  size_t dumpLen = nbytes < 64 ? nbytes : 64;
  for (size_t i = 0; i < dumpLen; i++) {
    if (i % 16 == 0) std::cout << std::endl << "    ";
    printf("%02x ", ((const uint8_t *)buf)[i]);
  }
  std::cout << std::endl;
  initializeSsl();
  BIO_write(readBio, buf, nbytes);

  auto ret = SSL_accept(ssl);
  std::cout << "SSL_accept ret=" << ret << std::endl;
  if (ret == -1) {
    auto error = SSL_get_error(ssl, ret);
    ERR_print_errors_fp(stdout);
    std::cout << "  SSL_accept error=" << error << std::endl;
    if (error != SSL_ERROR_WANT_READ)
      throw runtime_error("SSL_accept failed");
  }
  if (ret == 1) {
    std::cout << "  SSL handshake complete!" << std::endl;
    std::cout << "  Protocol: " << SSL_get_version(ssl) << std::endl;
    std::cout << "  Cipher: " << SSL_get_cipher_name(ssl) << std::endl;
  }

  std::vector<uint8_t> msg;
  pushBackInt16(msg, MessageType::SslHandshake);
  auto bufferSize = 512;
  char buffer[bufferSize];
  int len;
  while ((len = BIO_read(writeBio, buffer, bufferSize)) > 0) {
    std::copy(buffer, buffer + len, std::back_inserter(msg));
  }
  std::cout << "SSL handshake msg size=" << msg.size() << std::endl;
  sendMessage(0, EncryptionType::Plain | FrameType::Bulk, msg);
}

void AaCommunicator::initializeSsl() {
  if (ssl)
    return;
  ssl = SSL_new(ctx);
  readBio = BIO_new(BIO_s_mem());
  writeBio = BIO_new(BIO_s_mem());
  SSL_set_accept_state(ssl);
  SSL_set_bio(ssl, readBio, writeBio);
}

void AaCommunicator::initializeSslContext() {
  SSL_load_error_strings();
  OpenSSL_add_ssl_algorithms();
  const SSL_METHOD *method = SSLv23_server_method();

  ctx = SSL_CTX_new(method);
  if (!ctx) {
    throw std::runtime_error("Error while creating SSL context");
  }

  SSL_CTX_set_ecdh_auto(ctx, 1);
  if (SSL_CTX_use_certificate_file(ctx, CRT_FILE, SSL_FILETYPE_PEM) <= 0) {
    throw std::runtime_error("Error on SSL_CTX_use_certificate_file");
  }

  if (SSL_CTX_use_PrivateKey_file(ctx, PRIVKEY_FILE, SSL_FILETYPE_PEM) <= 0) {
    throw std::runtime_error("Error on SSL_CTX_use_PrivateKey_file");
  }

  DH *dh_2048 = NULL;
  FILE *paramfile = fopen(DHPARAM_FILE, "r");
  if (paramfile) {
    dh_2048 = PEM_read_DHparams(paramfile, NULL, NULL, NULL);
    fclose(paramfile);
  } else {
    throw std::runtime_error("Cannot read DH parameters file");
  }
  if (dh_2048 == NULL) {
    throw std::runtime_error("Reading DH parameters failed");
  }
  if (SSL_CTX_set_tmp_dh(ctx, dh_2048) != 1) {
    throw std::runtime_error("SSL_CTX_set_tmp_dh failed");
  }
  SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, &AaCommunicator::verifyCertificate);
  SSL_CTX_set_options(ctx, SSL_OP_NO_TLSv1_3);

  std::cout << "SSL context initialized:" << std::endl;
  std::cout << "  OpenSSL version: " << OpenSSL_version(OPENSSL_VERSION) << std::endl;
  std::cout << "  TLS 1.3 disabled: yes (SSL_OP_NO_TLSv1_3)" << std::endl;
}

int AaCommunicator::verifyCertificate(int preverify_ok,
                                      X509_STORE_CTX *x509_ctx) {
  return 1;
}

ssize_t AaCommunicator::handleMessage(int fd, const void *buf, size_t nbytes) {
  const uint8_t *byteView = (const uint8_t *)buf;
  int channel = byteView[0];
  int flags = byteView[1];
  bool encrypted = flags & 0x8;
  FrameType frameType = (FrameType)(flags & 0x3);
  int length = be16_to_cpu(*(__u16 *)(byteView + 2));
  std::cout << "handleMessage ch=" << channel << " flags=0x" << std::hex
            << flags << std::dec << " len=" << length
            << " encrypted=" << encrypted
            << " nbytes=" << nbytes
            << " frameType=" << (int)frameType << std::endl;
  if (debugLog) {
    std::cout << "  raw bytes:";
    size_t dumpLen = nbytes < 64 ? nbytes : 64;
    for (size_t i = 0; i < dumpLen; i++) {
      if (i % 16 == 0) std::cout << std::endl << "    ";
      printf("%02x ", byteView[i]);
    }
    std::cout << std::endl;
  }
  if (nbytes < 4 + length)
    throw std::runtime_error("nbytes<4+length");

  if (encrypted) {
    if (frameType == FrameType::Bulk) {
      // Single complete frame — decrypt immediately
      std::vector<uint8_t> msg(byteView + 4, byteView + 4 + length);
      Message message;
      message.channel = channel;
      message.flags = flags;
      try {
        message.content = decryptMessage(msg);
        handleMessageContent(message);
      } catch (const std::exception &ex) {
        std::cout << "  DECRYPTION FAILED: " << ex.what() << std::endl;
        std::cout << "  Trying raw bytes as unencrypted message..." << std::endl;
        if (length >= 2) {
          const __u16 *rawShort = (const __u16 *)(byteView + 4);
          int rawMsgType = be16_to_cpu(rawShort[0]);
          std::cout << "  Raw message type would be: 0x" << std::hex << rawMsgType << std::dec << std::endl;
          std::cout << "  Raw content:";
          for (int i = 0; i < length; i++) {
            if (i % 16 == 0) std::cout << std::endl << "    ";
            printf("%02x ", byteView[4 + i]);
          }
          std::cout << std::endl;
        }
        throw;
      }
    } else if (frameType == FrameType::First) {
      // First frame of a fragmented message — start accumulating
      // Content starts with 4-byte total length, then ciphertext
      if (debugLog) {
        std::cout << "  First frame: starting reassembly" << std::endl;
      }
      reassembling = true;
      reassemblyBuffer.clear();
      if (length > 4) {
        reassemblyBuffer.insert(reassemblyBuffer.end(), byteView + 8,
                                byteView + 4 + length);
      }
    } else if (frameType == (FrameType)0) {
      // Intermediate frame — continue accumulating
      if (!reassembling) {
        throw std::runtime_error("Intermediate frame without First");
      }
      if (debugLog) {
        std::cout << "  Intermediate frame: appending " << length << " bytes"
                  << std::endl;
      }
      reassemblyBuffer.insert(reassemblyBuffer.end(), byteView + 4,
                              byteView + 4 + length);
    } else if (frameType == FrameType::Last) {
      // Last frame — finish accumulating and process
      if (!reassembling) {
        throw std::runtime_error("Last frame without First");
      }
      reassemblyBuffer.insert(reassemblyBuffer.end(), byteView + 4,
                              byteView + 4 + length);
      reassembling = false;
      if (debugLog) {
        std::cout << "  Last frame: reassembly complete, total ciphertext="
                  << reassemblyBuffer.size() << " bytes" << std::endl;
      }
      Message message;
      message.channel = channel;
      message.flags = flags;
      message.content = decryptMessage(reassemblyBuffer);
      handleMessageContent(message);
      reassemblyBuffer.clear();
    } else {
      throw std::runtime_error("Unknown frame type");
    }
  } else {
    // Unencrypted message — no reassembly needed
    std::vector<uint8_t> msg(byteView + 4, byteView + 4 + length);
    Message message;
    message.channel = channel;
    message.flags = flags;
    message.content = msg;
    handleMessageContent(message);
  }
  return length + 4;
}

ssize_t AaCommunicator::getMessage(int fd, void *buf, size_t nbytes) {
  std::unique_lock<std::mutex> lk(sendQueueMutex);
  if (!sendQueueNotEmpty.wait_for(lk, 1s, [=] { return !sendQueue.empty(); })) {
    errno = EINTR;
    return 0;
  }

  // it should work up to about 16k, but we might get some weird hardware issues
  int maxSize = 2000;

  auto msg = sendQueue.front();
  uint32_t totalLength = msg.content.size();
  std::vector<uint8_t> msgBytes;
  if (msg.flags & EncryptionType::Encrypted) {
    if (debugLog) {
      std::cout << "getMessage: encrypting ch=" << (int)msg.channel
                << " flags=0x" << std::hex << (int)msg.flags << std::dec
                << " plaintext_len=" << (msg.content.size() - msg.offset)
                << std::endl;
      std::cout << "  plaintext:";
      {
        size_t start = msg.offset;
        size_t end = msg.content.size();
        size_t dumpLen = (end - start) < 64 ? (end - start) : 64;
        for (size_t i = 0; i < dumpLen; i++) {
          if (i % 16 == 0) std::cout << std::endl << "    ";
          printf("%02x ", msg.content[start + i]);
        }
      }
      std::cout << std::endl;
    }
    msgBytes.push_back(msg.channel);
    auto flags = msg.flags;
    std::vector<uint8_t>::iterator contentBegin;
    std::vector<uint8_t>::iterator contentEnd;
    // full frame
    if (msg.content.size() - msg.offset <= maxSize &&
        (flags & FrameType::Bulk)) {
      contentBegin = msg.content.begin() + msg.offset;
      contentEnd = msg.content.end();
      sendQueueBytes -= msg.content.size();
      if (isAudioMediaPacket(msg.channel, msg))
        audioQueueBytes -= msg.content.size();
      sendQueue.pop_front();
    }
    // first frame
    else if (msg.content.size() - msg.offset > maxSize &&
             (flags & FrameType::Bulk)) {
      flags = flags & ~FrameType::Bulk;
      flags = flags | FrameType::First;
      contentBegin = msg.content.begin() + msg.offset;
      contentEnd = msg.content.begin() + msg.offset + maxSize;
      sendQueue.front().flags = flags & ~FrameType::Bulk;
      sendQueue.front().offset += maxSize;
    }
    // intermediate frame
    else if (msg.content.size() - msg.offset > maxSize) {
      contentBegin = msg.content.begin() + msg.offset;
      contentEnd = msg.content.begin() + msg.offset + maxSize;
      sendQueue.front().flags = flags & ~FrameType::Bulk;
      sendQueue.front().offset += maxSize;
    }
    // last frame
    else {
      contentBegin = msg.content.begin() + msg.offset;
      contentEnd = msg.content.end();
      flags = flags | FrameType::Last;
      sendQueueBytes -= msg.content.size();
      if (isAudioMediaPacket(msg.channel, msg))
        audioQueueBytes -= msg.content.size();
      sendQueue.pop_front();
    }
    msgBytes.push_back(flags);
    auto ret = SSL_write(ssl, contentBegin.base(), contentEnd - contentBegin);
    if (ret < 0) {
      ERR_print_errors_fp(stdout);
      throw std::runtime_error("SSL_write error");
    }
    lk.unlock();
    auto encBuf = (uint8_t *)buf;
    auto offset = 4;
    if ((flags & FrameType::Bulk) == FrameType::First) {
      offset += 4;
    }
    auto length = BIO_read(writeBio, encBuf + offset, nbytes - offset);
    if (length < 0) {
      throw std::runtime_error("BIO_read error");
    }
    encBuf[0] = msg.channel;
    encBuf[1] = flags;
    encBuf[2] = (length >> 8);
    encBuf[3] = (length & 0xff);
    if ((flags & FrameType::Bulk) == FrameType::First) {
      encBuf[4] = ((totalLength >> 24) & 0xff);
      encBuf[5] = ((totalLength >> 16) & 0xff);
      encBuf[6] = ((totalLength >> 8) & 0xff);
      encBuf[7] = ((totalLength >> 0) & 0xff);
    }
    if (debugLog) {
      std::cout << "getMessage: encrypted to " << length
                << " bytes, total frame " << (length + offset) << " bytes"
                << std::endl;
      std::cout << "  ciphertext:";
      for (size_t i = 0; i < (size_t)length && i < 64; i++) {
        if (i % 16 == 0) std::cout << std::endl << "    ";
        printf("%02x ", encBuf[offset + i]);
      }
      std::cout << std::endl;
    }
    return length + offset;
  } else {
    sendQueueBytes -= msg.content.size();
    if (isAudioMediaPacket(msg.channel, msg))
      audioQueueBytes -= msg.content.size();
    sendQueue.pop_front();
    msgBytes.push_back(msg.channel);
    msgBytes.push_back(msg.flags);
    int length = msg.content.size();
    pushBackInt16(msgBytes, length);
    std::copy(msg.content.begin(), msg.content.end(),
              std::back_inserter(msgBytes));
    std::copy(msgBytes.begin(), msgBytes.end(), (uint8_t *)buf);
    return msgBytes.size();
  }
}

ssize_t AaCommunicator::handleEp0Message(int fd, const void *buf,
                                         size_t nbytes) {
  const usb_functionfs_event *event = (const usb_functionfs_event *)buf;
  for (size_t n = nbytes / sizeof *event; n; --n, ++event) {
    std::cout << "ep0 event " << (int)event->type << " " << std::endl;
    if (event->type == FUNCTIONFS_SUSPEND) {
      throw std::runtime_error("ep0 suspend");
    }
    if (event->type == FUNCTIONFS_DISABLE) {
      throw std::runtime_error("ep0 disable (USB disconnect)");
    }
  }
  return nbytes;
}

AaCommunicator::AaCommunicator(const Library &_lib, const std::string &dumpfile,
                               const std::string &gpsLink,
                               const std::string &geoclueSocket,
                               const std::string &_audioSource,
                               const std::string &gpsCsvLog)
    : lib(_lib), audioSource(_audioSource) {
  initializeSslContext();
  gpsFeed.open(gpsLink);
  gpsFeed.openSocket(geoclueSocket);
  gpsFeed.openCsvLog(gpsCsvLog);
  fill_n(channelTypeToChannelNumber, ChannelType::MaxValue, -1);
  fill_n(channelHandlers, UINT8_MAX + 1, nullptr);
  channelHandlers[0] = new DefaultChannelHandler(0);
  channelHandlers[0]->sendToClient.connect(
      [this](int clientId, uint8_t channelNumber, bool specific,
             std::vector<uint8_t> data) {
        gotMessage(clientId, channelNumber, specific, data);
      });
  channelHandlers[0]->sendToHeadunit.connect(
      [this](uint8_t channelNumber, uint8_t flags, std::vector<uint8_t> data) {
        sendMessage(channelNumber, flags, data);
      });
  cout << "dumpfile: " << dumpfile << endl;
  if (!audioSource.empty())
    cout << "audio: streaming to the headunit's media audio channel from "
         << audioSource << endl;

  if (!dumpfile.empty()) {
    pd = pcap_open_dead(DLT_NULL, 65535);
    pdumper = pcap_dump_open(pd, dumpfile.c_str());
  }
}

void AaCommunicator::setup(const Udc &udc) {
  mainGadget =
      unique_ptr<Gadget>(new Gadget(lib, 0x18d1, 0x2d00, rr("main_state")));
  mainGadget->setStrings("TAG", "AAServer", sr("TAGAAS"));

  auto tmpMountpoint = boost::filesystem::temp_directory_path() /
                       rr("AAServer_mp_loopback_main");
  create_directory(tmpMountpoint);
  ffs_function = unique_ptr<Function>(
      new FfsFunction(*mainGadget, rr("ffs_main"), tmpMountpoint.c_str()));

  auto configuration = new Configuration(*mainGadget, "c0");
  configuration->addFunction(*ffs_function, "ffs_main");

  ep0fd = open((tmpMountpoint / "ep0").c_str(), O_RDWR);
  write_descriptors_accessory(ep0fd);
  ep1fd = open((tmpMountpoint / "ep1").c_str(), O_RDWR);
  ep2fd = open((tmpMountpoint / "ep2").c_str(), O_RDWR);

  startThread(ep0fd, readWraper,
              [=](auto &&... args) { return handleEp0Message(args...); });
  startThread(
      ep1fd, [=](auto &&... args) { return getMessage(args...); }, write);
  startThread(ep2fd, readWraper,
              [=](auto &&... args) { return handleMessage(args...); });

  mainGadget->enable(udc);
}

ssize_t AaCommunicator::readWraper(int fd, void *buf, size_t nbytes) {
  struct timeval timeout {
    1, 0
  };

  fd_set set;
  FD_ZERO(&set);
  FD_SET(fd, &set);

  auto rv = select(fd + 1, &set, NULL, NULL, &timeout);
  if (rv == -1) {
    return -1l;
  } else if (rv == 0) {
    errno = EINTR;
    return 0l;
  } else
    return read(fd, buf, nbytes); /* there was data to read */
}

void AaCommunicator::startThread(
    int fd, std::function<ssize_t(int, void *, size_t)> readFun,
    std::function<ssize_t(int, const void *, size_t)> writeFun) {
  auto td = new ThreadDescriptor();
  td->fd = fd;
  td->readFun = readFun;
  td->writeFun = writeFun;
  td->endFun = [this](const std::exception &ex) { threadTerminated(ex); };
  td->checkTerminate = [this]() { return threadFinished; };
  threads.push_back(std::thread(&AaCommunicator::dataPump, td));
}

void AaCommunicator::dataPump(ThreadDescriptor *t) {
  int bufSize = 100 * 1024;
  char buffer[bufSize];

  signal(SIGUSR1, [](int) {});

  const vector<int> transientErrors = {EINTR, EAGAIN, ESHUTDOWN, ENOMEM};

  for (;;) {
    try {
      auto length =
          checkError(t->readFun(t->fd, buffer, bufSize), transientErrors);
      if (t->checkTerminate()) {
        return;
      }
      auto start = 0;
      while (length > 0) {
        auto partLength =
            checkError(t->writeFun(t->fd, (char *)buffer + start, length),
                       transientErrors);
        if (t->checkTerminate()) {
          return;
        }
        length -= partLength;
        start += partLength;
      }
    } catch (const std::exception &ex) {
      t->endFun(ex);
      break;
    }
  }
  return;
}

void AaCommunicator::threadTerminated(const std::exception &ex) {
  {
    std::unique_lock<std::mutex> lk(m);
    threadFinished = true;
  }
  cv.notify_all();
  error(ex);
}

AaCommunicator::~AaCommunicator() {
  {
    std::unique_lock<std::mutex> lk(m);
    threadFinished = true;
  }

  // workaround for blocking read
  for (auto &&th : threads) {
    pthread_kill(th.native_handle(), SIGUSR1);
  }
  for (auto &&th : threads) {
    th.join();
  }

  if (ep2fd != -1)
    close(ep2fd);
  if (ep1fd != -1)
    close(ep1fd);
  if (ep0fd != -1)
    close(ep0fd);
  if (pdumper)
    pcap_dump_close(pdumper);
  if (pd)
    pcap_close(pd);
}
