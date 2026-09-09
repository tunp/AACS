// Distributed under GPLv3 only as specified in repository's root LICENSE file

#include "ModeSwitcher.h"
#include "Configuration.h"
#include "FfsFunction.h"
#include "Function.h"
#include "Gadget.h"
#include "Library.h"
#include "MassStorageFunction.h"
#include "ModeSwitcher.h"
#include "Udc.h"
#include "descriptors.h"
#include "utils.h"
#include <algorithm>
#include <boost/filesystem.hpp>
#include <boost/filesystem/operations.hpp>
#include <fcntl.h>
#include <iostream>
#include <linux/usb/functionfs.h>
#include <unistd.h>

ssize_t ModeSwitcher::handleSwitchMessage(int fd, const void *buf,
                                          size_t nbytes) {
  const usb_functionfs_event *event = (const usb_functionfs_event *)buf;
  for (size_t n = nbytes / sizeof *event; n; --n, ++event) {
    std::cout << "event type=" << (int)event->type << std::endl;
    if (event->type == FUNCTIONFS_SETUP) {
      const struct usb_ctrlrequest &setup = event->u.setup;
      std::cout << "SETUP: bRequestType=0x" << std::hex << (int)setup.bRequestType
                << " bRequest=" << std::dec << (int)setup.bRequest
                << " wValue=0x" << std::hex << setup.wValue
                << " wIndex=0x" << setup.wIndex
                << " wLength=" << std::dec << setup.wLength << std::endl;
      if (setup.bRequestType & USB_DIR_IN) {
        if (setup.bRequest == 51) {
          auto ret = write(fd, "\002\000", 2);
          std::cout << "Got 51, write=" << ret << std::endl;
        }
      } else {
        if (setup.wLength > 0) {
          uint8_t data[256];
          auto len = std::min((int)setup.wLength, (int)sizeof(data));
          auto rlen = checkError(read(fd, data, len), {EINTR, EAGAIN});
          std::cout << "Read data phase: " << rlen << " bytes" << std::endl;
          if (setup.bRequest == 52) {
            std::cout << "Got 52, wIndex=" << setup.wIndex << std::endl;
          }
        }
        if (setup.bRequest == 53) {
          std::cout << "Got 53, exit" << std::endl;
          return 0;
        }
      }
    }
  }
  return nbytes;
}

void ModeSwitcher::handleSwitchToAccessoryMode(const Library &lib) {
  Gadget initialGadget(lib, 0x18d1, 0x4ee1, rr("initial_state"));
  initialGadget.setStrings("TAG", "AAServer", sr("TAGAAS"));

  auto tmpMountpoint = boost::filesystem::temp_directory_path() /
                       rr("AAServer_mp_loopback_initial");
  create_directory(tmpMountpoint);
  FfsFunction ffs_function(initialGadget, rr("ffs_initial"),
                           tmpMountpoint.c_str());

  Configuration configuration(initialGadget, "c0");
  configuration.addFunction(ffs_function, "loopback_initial");

  auto fd = open((tmpMountpoint / "ep0").c_str(), O_RDWR);
  write_descriptors_default(fd);

  auto udc = Udc::getUdcById(lib, 0);
  initialGadget.enable(udc);

  auto eSize = sizeof(struct usb_functionfs_event);
  auto bufSize = 4 * eSize;
  uint8_t buffer[bufSize];
  for (;;) {
    std::cout << "pre read" << std::endl;
    auto length = checkError(read(fd, buffer, bufSize), {EINTR, EAGAIN});
    std::cout << "post read: " << length << std::endl;
    if (length == 0)
      continue;
    if (length == -1)
      break;
    std::cout << "pre hSM" << std::endl;
    checkError(handleSwitchMessage(fd, buffer, length), {EINTR, EAGAIN});
    std::cout << "post hSM: " << length << std::endl;
    if (length == -1)
      break;
  }
  std::cout << "pre close fd" << std::endl;
  close(fd);
  std::cout << "post close fd" << std::endl;
}
