// Userspace multi-display, multi-bus DDC/CI probe using public IOKit APIs.
// Enumerates all IOFramebuffers with an attached AppleDisplay (no deprecated
// CGDisplayIOServicePort) and relaxes VCP type byte (reply[5]) to match the kext.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <mach/mach_time.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsLib.h>
#include <IOKit/i2c/IOI2CInterface.h>

static uint64_t ticks_for_ms(unsigned ms) {
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    long double ns = (long double)ms * 1e6L;
    return (uint64_t)(ns * (long double)tb.denom / (long double)tb.numer);
}

static int get_vcp(IOI2CConnectRef conn, uint8_t vcp, uint16_t *current, uint16_t *maximum, uint8_t *vcp_type) {
    uint8_t send[5] = {0x51, 0x82, 0x01, vcp, 0};
    uint8_t reply[11] = {0};
    send[4] = (uint8_t)(0x6e ^ send[0] ^ send[1] ^ send[2] ^ send[3]);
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
    // reply[3] == 0 means No Error; reply[5] is VCP type (0=Continuous, 1=Non-continuous).
    if (reply[3] != 0 || reply[4] != vcp) return 0;
    uint8_t sum = 0x50;
    for (unsigned i = 0; i < 11; i++) sum ^= reply[i];
    if (sum) return 0;
    *maximum = (uint16_t)((reply[6] << 8) | reply[7]);
    *current = (uint16_t)((reply[8] << 8) | reply[9]);
    if (vcp_type) *vcp_type = reply[5];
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

static uint32_t read_u32_prop(io_registry_entry_t entry, CFStringRef key) {
    CFTypeRef ref = IORegistryEntryCreateCFProperty(entry, key, kCFAllocatorDefault, 0);
    uint32_t val = 0;
    if (ref) {
        if (CFGetTypeID(ref) == CFNumberGetTypeID()) {
            int64_t tmp = 0;
            if (CFNumberGetValue((CFNumberRef)ref, kCFNumberSInt64Type, &tmp)) val = (uint32_t)tmp;
        }
        CFRelease(ref);
    }
    return val;
}

static io_service_t find_attached_apple_display(io_service_t fb) {
    io_iterator_t iter = 0;
    if (IORegistryEntryCreateIterator(fb, kIOServicePlane, kIORegistryIterateRecursively, &iter) != KERN_SUCCESS) {
        return 0;
    }
    io_service_t found = 0;
    io_service_t obj = 0;
    while ((obj = IOIteratorNext(iter)) != 0) {
        io_name_t cls = {0};
        if (IOObjectGetClass(obj, cls) == KERN_SUCCESS && strcmp(cls, "AppleDisplay") == 0) {
            found = obj;
            break;
        }
        IOObjectRelease(obj);
    }
    IOObjectRelease(iter);
    return found;
}

int main(int argc, char **argv) {
    int do_set = 0;
    unsigned set_code = 0, set_val = 0;
    int target_display = -1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--set") == 0 && i + 1 < argc) {
            const char *arg = argv[++i];
            if (sscanf(arg, "0x%x=%u", &set_code, &set_val) != 2 &&
                sscanf(arg, "%u=%u", &set_code, &set_val) != 2) {
                fprintf(stderr, "usage: %s [--display N] [--set VCP=VALUE]\n", argv[0]);
                return 2;
            }
            do_set = 1;
        } else if (strcmp(argv[i], "--display") == 0 && i + 1 < argc) {
            target_display = atoi(argv[++i]);
        } else {
            fprintf(stderr, "usage: %s [--display N] [--set VCP=VALUE]\n", argv[0]);
            return 2;
        }
    }

    io_iterator_t fb_iter = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &fb_iter) != KERN_SUCCESS) {
        fprintf(stderr, "failed to enumerate IOFramebuffer\n");
        return 2;
    }

    unsigned disp_idx = 0;
    io_service_t fb = 0;
    while ((fb = IOIteratorNext(fb_iter)) != 0) {
        io_service_t disp = find_attached_apple_display(fb);
        if (!disp) {
            IOObjectRelease(fb);
            continue;
        }

        if (target_display >= 0 && (int)disp_idx != target_display) {
            IOObjectRelease(disp);
            IOObjectRelease(fb);
            disp_idx++;
            continue;
        }

        io_name_t fb_name = {0};
        IORegistryEntryGetName(fb, fb_name);
        uint32_t fb_dep = read_u32_prop(fb, CFSTR("IOFBDependentIndex"));
        uint32_t vid = read_u32_prop(disp, CFSTR("DisplayVendorID"));
        uint32_t pid = read_u32_prop(disp, CFSTR("DisplayProductID"));
        uint32_t ser = read_u32_prop(disp, CFSTR("DisplaySerialNumber"));

        IOItemCount bus_count = 0;
        IOFBGetI2CInterfaceCount(fb, &bus_count);
        printf("[Display %u] fb=%s@%u edid=%04x:%04x:%08x i2c_buses=%u\n",
               disp_idx, fb_name, fb_dep, vid, pid, ser, (unsigned)bus_count);

        for (IOItemCount b = 0; b < bus_count; b++) {
            io_service_t iface = 0;
            if (IOFBCopyI2CInterfaceForBus(fb, b, &iface) != kIOReturnSuccess || !iface) {
                printf("  [bus %u] open interface failed\n", (unsigned)b);
                continue;
            }
            IOI2CConnectRef conn = NULL;
            if (IOI2CInterfaceOpen(iface, 0, &conn) != kIOReturnSuccess || !conn) {
                printf("  [bus %u] IOI2CInterfaceOpen failed\n", (unsigned)b);
                IOObjectRelease(iface);
                continue;
            }

            if (do_set && (target_display >= 0 || disp_idx == 0)) {
                int ok = set_vcp(conn, (uint8_t)set_code, (uint16_t)set_val);
                printf("  [bus %u] set vcp=0x%02x value=%u: %s\n",
                       (unsigned)b, set_code, set_val, ok ? "OK" : "FAIL");
                usleep(150000);
            }

            const uint8_t vcps[] = {0x10, 0x62, 0x8D, 0x60, 0xD6};
            for (unsigned v = 0; v < sizeof(vcps); v++) {
                uint16_t current = 0, maximum = 0;
                uint8_t vtype = 0;
                if (get_vcp(conn, vcps[v], &current, &maximum, &vtype)) {
                    printf("  [bus %u] vcp=0x%02x current=%u maximum=%u type=%u\n",
                           (unsigned)b, vcps[v], current, maximum, vtype);
                } else {
                    printf("  [bus %u] vcp=0x%02x unsupported/error\n", (unsigned)b, vcps[v]);
                }
                usleep(45000);
            }

            IOI2CInterfaceClose(conn, 0);
            IOObjectRelease(iface);
        }

        IOObjectRelease(disp);
        IOObjectRelease(fb);
        disp_idx++;
    }
    IOObjectRelease(fb_iter);

    if (disp_idx == 0) {
        fprintf(stderr, "no external AppleDisplay found\n");
        return 1;
    }
    return 0;
}
