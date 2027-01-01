// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// The descriptors this device presents: one configuration holding a CDC-ACM pair of
// interfaces, so that a host binds a serial driver without knowing anything about the
// board. The device descriptor's VID/PID is the Linux Foundation gadget pair the same
// class uses everywhere else; nothing here impersonates an Apple device.
#ifndef NATIVE_USB_DESCRIPTORS_H
#define NATIVE_USB_DESCRIPTORS_H

#include <stdint.h>

#include "Dwc3Regs.h"

namespace usb {

// ---------------------------------------------------------------------------
// Requests this driver answers (USB 2.0 chapter 9)
// ---------------------------------------------------------------------------
constexpr uint8_t kRequestGetStatus        = 0x00;
constexpr uint8_t kRequestClearFeature     = 0x01;
constexpr uint8_t kRequestSetFeature       = 0x03;
constexpr uint8_t kRequestSetAddress       = 0x05;
constexpr uint8_t kRequestGetDescriptor    = 0x06;
constexpr uint8_t kRequestGetConfiguration = 0x08;
constexpr uint8_t kRequestSetConfiguration = 0x09;
constexpr uint8_t kRequestGetInterface     = 0x0a;
constexpr uint8_t kRequestSetInterface     = 0x0b;
constexpr uint8_t kRequestSetLineCoding    = 0x20;   // CDC class, host -> device
constexpr uint8_t kRequestGetLineCoding    = 0x21;   // CDC class, device -> host
constexpr uint8_t kRequestSetControlLine   = 0x22;

constexpr uint8_t kDescriptorDevice        = 0x01;
constexpr uint8_t kDescriptorConfiguration = 0x02;
constexpr uint8_t kDescriptorString        = 0x03;

constexpr uint8_t kInterfaceComm  = 0;   // bInterfaceNumber of the CDC control interface
constexpr uint8_t kInterfaceData  = 1;   // bInterfaceNumber of the CDC data interface

// Physical endpoint numbers as the controller counts them: (index << 1) | direction
// (gadget.c: u8 epnum = (i << 1) | (!!direction)). EP1 IN is 3, EP2 OUT is 4, EP3 IN is 7.
constexpr uint8_t kEpNotify  = 3;   // 0x81, interrupt IN, CDC notifications
constexpr uint8_t kEpDataOut = 4;   // 0x02, bulk OUT, host -> device
constexpr uint8_t kEpDataIn  = 7;   // 0x83, bulk IN, device -> host

constexpr uint16_t kNotifyMaxPacket = 16;
constexpr uint16_t kDataMaxPacket   = 512;   // high speed bulk
constexpr uint8_t  kNotifyInterval  = 10;    // bInterval, in microframes: 64 ms at high speed
constexpr uint32_t kConfigurationBytes = 67;

// Copies at most `capacity` bytes of the device descriptor and returns how many it wrote.
uint32_t deviceDescriptor(uint8_t *out, uint32_t capacity);
// Same for the single configuration descriptor; the configuration is the whole tree
// (configuration, both interfaces and their endpoints) as the host expects it.
uint32_t configurationDescriptor(uint8_t *out, uint32_t capacity);
// String descriptor `index` in UTF-16LE; index 0 is the language list.
uint32_t stringDescriptor(uint8_t index, uint8_t *out, uint32_t capacity);

}   // namespace usb

#endif   // NATIVE_USB_DESCRIPTORS_H
