#include "DDCProtocol.hpp"
#include "Target.hpp"
#include <cassert>
#include <cstring>
#include <cstdio>

int main() {
    unsigned char reply[] = {0x6e, 0x88, 0x02, 0x00, 0x10, 0x00, 0x00, 0x64, 0x00, 0x48, 0x88};
    auto value = dhddc::decode(reply, sizeof(reply), 0x10);
    assert(value.valid && value.current == 72 && value.maximum == 100);
    assert(dhddc::percent(value.current, value.maximum) == 72);
    reply[4] = 0x62;
    assert(!dhddc::decode(reply, sizeof(reply), 0x10).valid);
    unsigned char get[5];
    dhddc::getPacket(0x62, get);
    const unsigned char expectedGet[] = {0x51, 0x82, 0x01, 0x62, 0xde};
    assert(!memcmp(get, expectedGet, sizeof(get)));
    unsigned char set[7];
    dhddc::setPacket(0x62, 30, set);
    const unsigned char expectedSet[] = {0x51, 0x84, 0x03, 0x62, 0x00, 0x1e, 0xc4};
    assert(!memcmp(set, expectedSet, sizeof(set)));

    // 写路径用请求百分比直接换算，不再读回；量程与钳位必须稳定。
    assert(dhddc::rawFromPercent(0, 100) == 0);
    assert(dhddc::rawFromPercent(100, 100) == 100);
    assert(dhddc::rawFromPercent(50, 255) == 128);
    assert(dhddc::rawFromPercent(1, 255) == 3);
    assert(dhddc::rawFromPercent(150, 100) == 100);
    assert(dhddc::rawFromPercent(50, 0) == 0);

    unsigned char target[128] = {0};
    target[8] = 0x4a; target[9] = 0xcd; target[10] = 0x40; target[11] = 0x27;
    assert(dhtarget::matches(false, target, sizeof(target)));
    unsigned char other[128] = {0};
    other[8] = 0x10; other[9] = 0xac; other[10] = 0x4b; other[11] = 0xa0;
    assert(!dhtarget::matches(false, other, sizeof(other)));
    assert(dhtarget::matches(true, other, sizeof(other)));
    puts("PASS: DisplayHelper DDC codec and target policy");
}
