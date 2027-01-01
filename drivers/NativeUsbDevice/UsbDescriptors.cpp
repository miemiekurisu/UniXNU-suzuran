// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <libkern/libkern.h>

#include "UsbDescriptors.h"

namespace usb {
namespace {

// 18 bytes, USB 2.0 high speed, CDC device class handled per interface.
const uint8_t kDevice[] = {
    18, kDescriptorDevice,
    0x00, 0x02,          // bcdUSB 2.00
    0x02, 0x00, 0x00,    // class CDC, subclass and protocol from the interfaces
    dwc3::kEp0MaxPacket, // bMaxPacketSize0
    0x6b, 0x1d,          // idVendor 0x1d6b (Linux Foundation)
    0x04, 0x01,          // idProduct 0x0104 (multifunction composite gadget)
    0x00, 0x01,          // bcdDevice 1.00
    1, 2, 3,             // iManufacturer, iProduct, iSerialNumber
    1,                   // bNumConfigurations
};

// 67 bytes: configuration, CDC control interface with its four functional descriptors and
// its notification endpoint, then the data interface with a bulk pair.
const uint8_t kConfiguration[kConfigurationBytes] = {
    // configuration
    9, kDescriptorConfiguration,
    kConfigurationBytes & 0xff, kConfigurationBytes >> 8,
    2,                   // bNumInterfaces
    1,                   // bConfigurationValue
    0,                   // iConfiguration
    0x80,                // bmAttributes: bus powered, no remote wakeup
    0x32,                // bMaxPower: 100 mA
    // interface 0: communications, abstract control model
    9, 0x04, kInterfaceComm, 0, 1,
    0x02, 0x02, 0x01,    // CDC / ACM / AT commands
    0,
    // CDC header functional descriptor
    5, 0x24, 0x00, 0x10, 0x01,          // bcdCDC 1.10
    // CDC call management
    5, 0x24, 0x01, 0x00, kInterfaceData,
    // CDC abstract control management
    4, 0x24, 0x02, 0x02,
    // CDC union: interface 0 controls interface 1
    5, 0x24, 0x06, kInterfaceComm, kInterfaceData,
    // notification endpoint, interrupt IN
    7, 0x05, 0x81, 0x03,
    kNotifyMaxPacket & 0xff, kNotifyMaxPacket >> 8,
    kNotifyInterval,     // bInterval
    // interface 1: data
    9, 0x04, kInterfaceData, 0, 2,
    0x0a, 0x00, 0x00,    // CDC data
    0,
    // bulk OUT
    7, 0x05, 0x02, 0x02,
    kDataMaxPacket & 0xff, kDataMaxPacket >> 8,
    0,
    // bulk IN
    7, 0x05, 0x83, 0x02,
    kDataMaxPacket & 0xff, kDataMaxPacket >> 8,
    0,
};

const char *const kStrings[] = {
    "UniXNU",
    "Sony Xperia Z5 Dual",
    "BH901WJF4C",
};

uint32_t copyOut(const uint8_t *source, uint32_t bytes, uint8_t *out, uint32_t capacity)
{
    if (!out || capacity == 0) return 0;
    const uint32_t taken = bytes < capacity ? bytes : capacity;
    memcpy(out, source, taken);
    return taken;
}

}   // namespace

uint32_t deviceDescriptor(uint8_t *out, uint32_t capacity)
{
    return copyOut(kDevice, sizeof kDevice, out, capacity);
}

uint32_t configurationDescriptor(uint8_t *out, uint32_t capacity)
{
    return copyOut(kConfiguration, sizeof kConfiguration, out, capacity);
}

uint32_t stringDescriptor(uint8_t index, uint8_t *out, uint32_t capacity)
{
    if (!out || capacity < 2) return 0;

    if (index == 0) {
        if (capacity < 4) return 0;
        out[0] = 4;
        out[1] = kDescriptorString;
        out[2] = 0x09;          // language 0x0409, English (United States)
        out[3] = 0x04;
        return 4;
    }

    if (index > sizeof kStrings / sizeof kStrings[0]) return 0;

    const char *text = kStrings[index - 1];
    uint32_t characters = 0;
    while (text[characters] && characters < 126) characters++;

    uint32_t bytes = 2 + characters * 2;
    if (bytes > capacity) {
        bytes = capacity & ~1U;      // a string descriptor is always an even number of bytes
        if (bytes < 2) return 0;
        characters = (bytes - 2) / 2;
    }
    out[0] = static_cast<uint8_t>(2 + characters * 2);
    out[1] = kDescriptorString;
    for (uint32_t i = 0; i < characters; i++) {
        out[2 + i * 2] = static_cast<uint8_t>(text[i]);
        out[3 + i * 2] = 0;
    }
    return 2 + characters * 2;
}

}   // namespace usb
