// Userspace DDC/CI probe for the target monitor. Uses only public IOKit
// IOI2CInterface APIs, so it needs no kext and no reboot.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach/mach_time.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/i2c/IOI2CInterface.h>
#include <CoreGraphics/CoreGraphics.h>

static uint64_t ticks_for_ms(unsigned ms) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    long double ns = (long double)ms * 1e6L;
    return (uint64_t)(ns * (long double)tb.denom / (long double)tb.numer);
}

static int get_vcp(IOI2CConnectRef conn, uint8_t vcp, uint16_t *current, uint16_t *maximum) {
    uint8_t send[5] = {0x51, 0x82, 0x01, vcp, 0};
    uint8_t reply[11] = {0};
    send[4] = 0x6e ^ send[0] ^ send[1] ^ send[2] ^ send[3];
    IOI2CRequest request;
    memset(&request, 0, sizeof(request));
    request.sendTransactionType = kIOI2CSimpleTransactionType;
    request.replyTransactionType = kIOI2CSimpleTransactionType;
    request.sendAddress = 0x6e;
    request.replyAddress = 0x6f;
    request.replySubAddress = 0x51;
    request.sendBuffer = (vm_address_t)send;
    request.sendBytes = sizeof(send);
    request.replyBuffer = (vm_address_t)reply;
    request.replyBytes = sizeof(reply);
    request.minReplyDelay = ticks_for_ms(40);
    IOReturn kr = IOI2CSendRequest(conn, 0, &request);
    if (kr != kIOReturnSuccess || request.result != kIOReturnSuccess) return 0;
    if (request.replyBytes < 11 || reply[0] != 0x6e || reply[1] != 0x88 || reply[2] != 0x02) return 0;
    if (reply[3] != 0 || reply[4] != vcp || reply[5] != 0) return 0;
    uint8_t sum = 0x50;
    for (unsigned i = 0; i < 11; i++) sum ^= reply[i];
    if (sum) return 0;
    *maximum = (uint16_t)((reply[6] << 8) | reply[7]);
    *current = (uint16_t)((reply[8] << 8) | reply[9]);
    return 1;
}

static int set_vcp(IOI2CConnectRef conn, uint8_t vcp, uint16_t value) {
    uint8_t packet[7] = {0x51, 0x84, 0x03, vcp, (uint8_t)(value >> 8), (uint8_t)value, 0x6e};
    for (unsigned i = 0; i < 6; i++) packet[6] ^= packet[i];
    IOI2CRequest request;
    memset(&request, 0, sizeof(request));
    request.sendTransactionType = kIOI2CSimpleTransactionType;
    request.replyTransactionType = kIOI2CNoTransactionType;
    request.sendAddress = 0x6e;
    request.sendBuffer = (vm_address_t)packet;
    request.sendBytes = sizeof(packet);
    IOReturn kr = IOI2CSendRequest(conn, 0, &request);
    return kr == kIOReturnSuccess && request.result == kIOReturnSuccess;
}

int main(int argc, char **argv) {
    io_service_t fb = CGDisplayIOServicePort(CGMainDisplayID());
    if (!fb) { fprintf(stderr, "no main display framebuffer\n"); return 2; }
    IOItemCount count = 0;
    if (IOFBGetI2CInterfaceCount(fb, &count) != kIOReturnSuccess || count == 0) {
        fprintf(stderr, "no I2C interface (count=%u)\n", count);
        IOObjectRelease(fb);
        return 2;
    }
    io_service_t iface = 0;
    if (IOFBCopyI2CInterfaceForBus(fb, 0, &iface) != kIOReturnSuccess || !iface) {
        fprintf(stderr, "IOFBCopyI2CInterfaceForBus failed\n");
        IOObjectRelease(fb);
        return 2;
    }
    IOI2CConnectRef conn = NULL;
    if (IOI2CInterfaceOpen(iface, 0, &conn) != kIOReturnSuccess || !conn) {
        fprintf(stderr, "IOI2CInterfaceOpen failed\n");
        IOObjectRelease(iface);
        IOObjectRelease(fb);
        return 2;
    }

    if (argc >= 3 && strcmp(argv[1], "--set") == 0) {
        unsigned vcp = 0, value = 0;
        if (sscanf(argv[2], "0x%x=%u", &vcp, &value) != 2 && sscanf(argv[2], "%u=%u", &vcp, &value) != 2) {
            fprintf(stderr, "usage: %s --set VCP=VALUE\n", argv[0]);
            return 2;
        }
        int ok = set_vcp(conn, (uint8_t)vcp, (uint16_t)value);
        printf("set vcp=0x%02x value=%u: %s\n", vcp, value, ok ? "OK" : "FAIL");
        usleep(150000);
    }

    const uint8_t vcps[] = {0x10, 0x62, 0x8D, 0x60, 0xD6};
    for (unsigned i = 0; i < sizeof(vcps); i++) {
        uint16_t current = 0, maximum = 0;
        if (get_vcp(conn, vcps[i], &current, &maximum))
            printf("vcp=0x%02x current=%u maximum=%u\n", vcps[i], current, maximum);
        else
            printf("vcp=0x%02x unsupported/error\n", vcps[i]);
    }
    IOI2CInterfaceClose(conn, 0);
    IOObjectRelease(iface);
    IOObjectRelease(fb);
    return 0;
}
