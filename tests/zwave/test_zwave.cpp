// Host tests for the Zwave*.cpp files; run_tests.py builds and runs them.
// All devices are made up.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <memory>
#include <new>
#include <string>
#include <vector>

#include "ZwaveCommand.h"
#include "zwave_vectors.h"

static int failures = 0;
static int checks = 0;
static bool failAllocation = false;

void* operator new(size_t size, const std::nothrow_t&) noexcept {
    return failAllocation ? nullptr : malloc(size);
}

#define CHECK(condition)                                                    \
    do {                                                                    \
        ++checks;                                                           \
        if (!(condition)) {                                                 \
            ++failures;                                                     \
            printf("  FAILED %s:%d: %s\n", __func__, __LINE__, #condition); \
        }                                                                   \
    } while (false)

using Outcome = ZwaveDevices::Outcome;
using Transition = ZwaveDevices::Transition;
using P = ZwaveProperty;
using Step = ZwaveStepKind;

// A record with the checksum that run_tests.py calculated for it. The text
// has to be one plain string, because the script looks for it.
static std::string ZR(const char* body) {
    for (const auto& vector : kVectors) {
        if (strcmp(vector.body, body) == 0) return vector.line;
    }
    printf("no vector for: %s\n", body);
    exit(2);
}

struct Parsed {
    ZwaveParse result;
    ZwaveRecord record;
};

// An allocation of exactly the line's size lets the sanitizer see any read
// past the end.
static std::vector<Parsed> parseAll(const std::string& line) {
    std::unique_ptr<char[]> copy(new char[line.size()]);
    memcpy(copy.get(), line.data(), line.size());
    std::vector<Parsed> found;
    size_t offset = 0;
    while (true) {
        Parsed parsed{};
        parsed.result =
            parseZwaveRecord(copy.get(), line.size(), offset, parsed.record);
        if (offset > line.size()) {
            printf("offset past the end\n");
            exit(2);
        }
        if (parsed.result == ZwaveParse::NoMarker) return found;
        found.push_back(parsed);
    }
}

// For a line with at most one record.
static ZwaveParse parse(const std::string& line, ZwaveRecord& record) {
    const std::vector<Parsed> found = parseAll(line);
    CHECK(found.size() <= 1);
    if (found.empty()) return ZwaveParse::NoMarker;
    record = found[0].record;
    return found[0].result;
}

static ZwaveParse parse(const std::string& line) {
    ZwaveRecord record;
    return parse(line, record);
}

static const char kHello[] =
    "ZWB1 t=hello v=1 build=20010 boot=37 up=250 set=1 dev=6 *1CEE";
static const char kPushOn[] = "ZWB1 t=push on=1 lq=0 *3D34";
static const std::vector<std::string> kPage1 = {
    "ZWB1 t=dev n=5 k=switch ch=1 sec=s2a ok=1 zone=0 nr=1 name=Porch%20Light *8AFC",
    "ZWB1 t=st n=5 c=0 p=on val=0 src=rep *76B6",
    "ZWB1 t=dev n=6 k=dimmer ch=1 sec=s0 ok=1 zone=0 nr=1 name=Hall *739F",
    "ZWB1 t=st n=6 c=0 p=level val=45 src=old *958F",
    "ZWB1 t=dev n=9 k=lock ch=1 sec=s2c ok=1 zone=0 nr=2 name=Side%20Door *B3C7",
    "ZWB1 t=st n=9 c=0 p=lock val=locked src=rep *D01C",
    "ZWB1 t=st n=9 c=0 p=bat val=80 src=old *4278",
    "ZWB1 t=dev n=14 k=sensor ch=1 sec=s2a ok=0 zone=20 nr=1 name=Back%20Window *C4B2",
    "ZWB1 t=st n=14 c=0 p=open val=- src=old *46E1",
    "ZWB1 t=dev n=20 k=switch ch=2 sec=s2u ok=1 zone=0 nr=2 name=Relay%20Box *2F6A",
    "ZWB1 t=st n=20 c=1 p=on val=0 src=old *FC4D",
    "ZWB1 t=st n=20 c=2 p=on val=- src=old *AF55",
};
static const char kEnd1[] =
    "ZWB1 t=end of=list cnt=12 next=30 boot=37 up=255 push=1 lq=0 *55B6";
static const std::vector<std::string> kPage2 = {
    "ZWB1 t=dev n=30 k=thermostat ch=1 sec=s2a ok=1 zone=0 nr=10 name=Living%20Room *BC50",
    "ZWB1 t=cap n=30 c=0 p=mode vals=off,heat,cool *9694",
    "ZWB1 t=cap n=30 c=0 p=fan vals=auto,on *9F20",
    "ZWB1 t=cap n=30 c=0 p=heat min=45.0 max=85.0 step=1.0 *4E7F",
    "ZWB1 t=cap n=30 c=0 p=cool min=60.0 max=95.0 step=1.0 *23F3",
    "ZWB1 t=st n=30 c=0 p=temp val=70.5 src=rep *FCD4",
    "ZWB1 t=st n=30 c=0 p=unit val=F src=rep *55A5",
    "ZWB1 t=st n=30 c=0 p=mode val=heat src=rep *F34A",
    "ZWB1 t=st n=30 c=0 p=fan val=auto src=old *3A3E",
    "ZWB1 t=st n=30 c=0 p=heat val=68.0 src=rep *2465",
    "ZWB1 t=st n=30 c=0 p=cool val=76.0 src=old *9D49",
};
static const char kEnd2[] =
    "ZWB1 t=end of=list cnt=11 next=0 boot=37 up=257 push=1 lq=0 *780C";
// Pushed and listed forms of the same change.
static const char kPushed1[] = "ZWB1 t=st n=5 c=0 p=on val=1 src=rep q=1 *E11D";
static const char kPushed3[] = "ZWB1 t=st n=5 c=0 p=on val=1 src=rep q=3 *C15F";
static const char kOn[] = "ZWB1 t=st n=5 c=0 p=on val=1 src=rep *9D95";

static Outcome feed(ZwaveDevices& table, const std::string& line,
                    uint32_t now = 0) {
    ZwaveRecord record;
    const ZwaveParse result = parse(line, record);
    CHECK(result == ZwaveParse::Valid);
    return result == ZwaveParse::Valid ? table.apply(record, now)
                                       : Outcome::Ignored;
}

static bool wants(const ZwaveDevices& table, Step kind, uint8_t node = 0) {
    const ZwaveStep step = table.nextStep();
    return step.kind == kind && step.node == node;
}

// Sends the step the table asks for, after checking that it is the right one.
static void take(ZwaveDevices& table, Step kind, uint8_t node = 0,
                 uint32_t now = 0) {
    CHECK(wants(table, kind, node));
    table.begin(table.nextStep(), now);
    CHECK(wants(table, Step::None));
}

static void feedPage(ZwaveDevices& table, const std::vector<std::string>& page,
                     const char* end, int skip = -1) {
    for (int index = 0; index < static_cast<int>(page.size()); ++index) {
        if (index != skip) feed(table, page[index]);
    }
    feed(table, end);
}

static void readList(ZwaveDevices& table) {
    take(table, Step::List, 1);
    feedPage(table, kPage1, kEnd1);
    take(table, Step::List, 30);
    feedPage(table, kPage2, kEnd2);
}

static void start(ZwaveDevices& table) {
    CHECK(feed(table, kHello) == Outcome::Resync);
    take(table, Step::Push);
    feed(table, kPushOn);
    readList(table);
    CHECK(table.listKnown() && wants(table, Step::None));
}

static ZwaveRecord stateRecord(uint8_t node, uint8_t channel, P property,
                               int16_t value) {
    ZwaveRecord record{};
    record.type = ZwaveRecordType::State;
    record.state = {node, channel, property, ZwaveSource::Reported, value};
    return record;
}

static ZwaveRecord deviceRecord(uint8_t node, ZwaveKind kind,
                                uint16_t records = 1) {
    ZwaveRecord record{};
    record.type = ZwaveRecordType::Device;
    record.device.node = node;
    record.device.kind = kind;
    record.device.channels = 1;
    record.device.controllable = true;
    record.device.recordCount = records;
    return record;
}

static ZwaveRecord endRecord(uint16_t count, uint8_t next = 0,
                             uint8_t node = 0) {
    ZwaveRecord record{};
    record.type = ZwaveRecordType::End;
    record.end.node = node;
    record.end.next = next;
    record.end.push = true;
    record.end.count = count;
    record.end.boot = 37;
    return record;
}

static int16_t valueOf(const ZwaveDevices& table, uint8_t node,
                       uint8_t channel, P property) {
    const ZwaveValue* value = table.findValue(node, channel, property);
    return value == nullptr ? int16_t(-999) : value->value;
}

// ---- Parser ----

static void testCrc() {
    CHECK(zwaveCrc16("123456789", 9) == 0x29B1);
    CHECK(zwaveCrc16("", 0) == 0xFFFF);
    for (const auto& vector : kVectors) {
        const size_t length = strlen(vector.line) - 6;
        CHECK(zwaveCrc16(vector.line, length) ==
              strtoul(vector.line + length + 2, nullptr, 16));
    }
}

static void testSamples() {
    ZwaveRecord r;
    CHECK(parse(kHello, r) == ZwaveParse::Valid);
    CHECK(r.type == ZwaveRecordType::Hello && r.hello.version == 1 &&
          r.hello.build == 20010 && r.hello.boot == 37 &&
          r.hello.uptime == 250 && r.hello.control &&
          r.hello.deviceCount == 6 && r.sequence == 0);
    CHECK(parse(kPushOn, r) == ZwaveParse::Valid);
    CHECK(r.type == ZwaveRecordType::Push && r.push.on &&
          r.push.lastSequence == 0);

    CHECK(parse(kPage1[0], r) == ZwaveParse::Valid);
    CHECK(r.type == ZwaveRecordType::Device && r.device.node == 5 &&
          r.device.kind == ZwaveKind::Switch && r.device.channels == 1 &&
          r.device.security == ZwaveSecurity::S2Authenticated &&
          r.device.reachable == ZwaveReachable::Yes && r.device.zone == 0 &&
          r.device.controllable && r.device.recordCount == 1);
    CHECK(strcmp(r.device.name, "Porch Light") == 0);
    CHECK(parse(kPage1[1], r) == ZwaveParse::Valid);
    CHECK(r.type == ZwaveRecordType::State && r.state.node == 5 &&
          r.state.channel == 0 && r.state.property == P::On &&
          r.state.value == 0 && r.state.source == ZwaveSource::Reported);
    CHECK(parse(kPage1[2], r) == ZwaveParse::Valid);
    CHECK(r.device.kind == ZwaveKind::Dimmer &&
          r.device.security == ZwaveSecurity::S0);
    CHECK(parse(kPage1[3], r) == ZwaveParse::Valid);
    CHECK(r.state.property == P::Level && r.state.value == 45 &&
          r.state.source == ZwaveSource::Old);
    CHECK(parse(kPage1[4], r) == ZwaveParse::Valid);
    CHECK(r.device.kind == ZwaveKind::Lock && r.device.recordCount == 2 &&
          r.device.security == ZwaveSecurity::S2Access);
    CHECK(parse(kPage1[5], r) == ZwaveParse::Valid);
    CHECK(r.state.property == P::Lock && r.state.value == kZwaveLocked);
    CHECK(parse(kPage1[6], r) == ZwaveParse::Valid);
    CHECK(r.state.property == P::Battery && r.state.value == 80);
    CHECK(parse(kPage1[7], r) == ZwaveParse::Valid);
    CHECK(r.device.kind == ZwaveKind::Sensor && r.device.zone == 20 &&
          r.device.reachable == ZwaveReachable::No);
    CHECK(parse(kPage1[8], r) == ZwaveParse::Valid);
    CHECK(r.state.property == P::Open && r.state.value == kZwaveUnknown);
    CHECK(parse(kPage1[9], r) == ZwaveParse::Valid);
    CHECK(r.device.channels == 2 &&
          r.device.security == ZwaveSecurity::S2Unauthenticated);
    CHECK(parse(kPage1[10], r) == ZwaveParse::Valid);
    CHECK(r.state.channel == 1 && r.state.value == 0);
    CHECK(parse(kPage1[11], r) == ZwaveParse::Valid);
    CHECK(r.state.channel == 2 && r.state.value == kZwaveUnknown);
    CHECK(parse(kEnd1, r) == ZwaveParse::Valid);
    CHECK(r.type == ZwaveRecordType::End && r.end.node == 0 &&
          r.end.count == 12 && r.end.next == 30 && r.end.boot == 37 &&
          r.end.uptime == 255 && r.end.push && r.end.lastSequence == 0);

    CHECK(parse(kPage2[0], r) == ZwaveParse::Valid);
    CHECK(r.device.kind == ZwaveKind::Thermostat &&
          r.device.recordCount == 10);
    CHECK(parse(kPage2[1], r) == ZwaveParse::Valid);
    CHECK(r.type == ZwaveRecordType::Capability && r.capability.node == 30 &&
          r.capability.property == P::Mode && r.capability.values == 7);
    CHECK(parse(kPage2[2], r) == ZwaveParse::Valid);
    CHECK(r.capability.property == P::Fan && r.capability.values == 3);
    CHECK(parse(kPage2[3], r) == ZwaveParse::Valid);
    CHECK(r.capability.property == P::Heat && r.capability.minimum == 450 &&
          r.capability.maximum == 850 && r.capability.step == 10);
    CHECK(parse(kPage2[4], r) == ZwaveParse::Valid);
    CHECK(r.capability.property == P::Cool && r.capability.minimum == 600 &&
          r.capability.maximum == 950);
    const int16_t values[] = {705, kZwaveFahrenheit, kZwaveModeHeat,
                              kZwaveFanAuto, 680, 760};
    for (int index = 0; index < 6; ++index) {
        CHECK(parse(kPage2[5 + index], r) == ZwaveParse::Valid);
        CHECK(r.state.node == 30 && r.state.value == values[index]);
    }
    CHECK(parse(kEnd2, r) == ZwaveParse::Valid);
    CHECK(r.end.count == 11 && r.end.next == 0);

    CHECK(parse("ZWB1 t=ack id=101 r=ok *F5CA", r) == ZwaveParse::Valid);
    CHECK(r.type == ZwaveRecordType::Ack && r.reply.id == 101 &&
          r.reply.reply == ZwaveReply::Ok);
    CHECK(parse("ZWB1 t=st n=20 c=2 p=on val=1 src=rep q=1 *06E7", r) ==
          ZwaveParse::Valid);
    CHECK(r.state.node == 20 && r.state.channel == 2 && r.state.value == 1 &&
          r.sequence == 1);
    CHECK(parse("ZWB1 t=res id=101 r=ok *4EEC", r) == ZwaveParse::Valid);
    CHECK(r.type == ZwaveRecordType::Result && r.reply.id == 101);
    const struct {
        const char* line;
        uint16_t id;
        ZwaveReason reason;
    } refusals[] = {
        {"ZWB1 t=ack id=102 r=no e=node *ADA2", 102, ZwaveReason::Node},
        {"ZWB1 t=ack id=0 r=no e=crc *7908", 0, ZwaveReason::Checksum},
        {"ZWB1 t=ack id=103 r=no e=late *1DDB", 103, ZwaveReason::Late},
        {"ZWB1 t=ack id=101 r=no e=dup *F5C2", 101, ZwaveReason::Duplicate},
    };
    for (const auto& refusal : refusals) {
        CHECK(parse(refusal.line, r) == ZwaveParse::Valid);
        CHECK(r.type == ZwaveRecordType::Ack && r.reply.id == refusal.id &&
              r.reply.reply == ZwaveReply::No &&
              r.reply.reason == refusal.reason);
    }
    CHECK(parse(kPushed1, r) == ZwaveParse::Valid && r.sequence == 1);
    CHECK(parse(kPushed3, r) == ZwaveParse::Valid && r.sequence == 3);

    CHECK(parse("[0:04:25.15]                            zwb:  ZWB1 t=st n=5 "
                "c=0 p=on val=1 src=rep *9D95", r) == ZwaveParse::Valid);
    CHECK(r.state.node == 5 && r.state.value == 1);
    CHECK(parse("ZWB1 t=st n=5 c=0 p=on[0:04:25.16] sensors_task:  Rx SW "
                "Supervisory Packet val=1 src=rep *9D95") ==
          ZwaveParse::Damaged);
    CHECK(parse("ZWB1 t=st n=5 c=0 p=on val=0 src=rep *9D95") ==
          ZwaveParse::Damaged);
    CHECK(parse("> zwb_set 101 20 2 on 1 272 *7806") == ZwaveParse::NoMarker);
}

static void testMarker() {
    ZwaveRecord r;
    size_t offset = 0;
    CHECK(parseZwaveRecord(nullptr, 0, offset, r) == ZwaveParse::NoMarker);
    for (const char* line : {"", "Z", "ZWB1", "zwave_: node 5",
                             "ZWB2 t=st *0000", "ZWB1:t=st", "zwb1 t=st *0000",
                             "invalid command"}) {
        CHECK(parse(line) == ZwaveParse::NoMarker);
    }
    for (const char* line : {"ZWB1 ", "ZWB1 t=st n=5", "ZWB1 *", "ZWB1 *1234",
                             "ZWB1 t=st n=5 c=0 p=on val=1 src=rep",
                             "ZWB1 t=st n=5 c=0 p=on val=1 src=rep *",
                             "ZWB1 t=st n=5 c=0 p=on val=1 src=rep *9D9",
                             "ZWB1 t=st n=5 c=0 p=on val=1 src=rep *9d95",
                             "ZWB1 t=st n=5 c=0 p=on val=1 src=rep *9D9G",
                             "ZWB1 t=st n=5 c=0 p=on val=1 src=rep*9D95"}) {
        CHECK(parse(line) == ZwaveParse::Damaged);
    }

    // Two records in one line, whole or cut.
    const std::string on = kOn;
    const std::string level = kPage1[3];
    for (const char* between : {"", " ", "\r", "[0:04:25.16] task: text "}) {
        const auto found = parseAll(on + between + level);
        CHECK(found.size() == 2 && found[0].result == ZwaveParse::Valid &&
              found[0].record.state.node == 5 &&
              found[1].result == ZwaveParse::Valid &&
              found[1].record.state.node == 6);
    }
    auto found = parseAll("ZWB1 t=st n=5 c=" + level);
    CHECK(found.size() == 2 && found[0].result == ZwaveParse::Damaged &&
          found[1].result == ZwaveParse::Valid &&
          found[1].record.state.node == 6);
    for (const std::string& cut : {std::string("ZWB1 t=st n=6 c=0"),
                                   level.substr(0, level.size() - 1)}) {
        found = parseAll(on + cut);
        CHECK(found.size() == 2 && found[0].result == ZwaveParse::Valid &&
              found[0].record.state.node == 5 &&
              found[1].result == ZwaveParse::Damaged);
    }
    CHECK(parse(on + "\r") == ZwaveParse::Valid);
    // A name that looks like a marker.
    CHECK(parse(ZR("t=dev n=5 k=switch ch=1 sec=s0 ok=1 zone=0 nr=1 name=My%20ZWB1"), r) ==
          ZwaveParse::Valid);
    CHECK(strcmp(r.device.name, "My ZWB1") == 0);
}

static void testLength() {
    ZwaveRecord r;
    const std::string exact = ZR("t=dev n=5 k=switch ch=1 sec=s0 ok=1 zone=0 nr=1 name=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    CHECK(exact.size() == kZwaveMaxRecordLength);
    CHECK(parse(exact, r) == ZwaveParse::Valid);
    CHECK(strlen(r.device.name) == kZwaveMaxNameLength);
    const std::string over = ZR("t=dev n=5 k=switch ch=1 sec=s0 ok=1 zone=0 nr=1 name=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    CHECK(over.size() == kZwaveMaxRecordLength + 1);
    CHECK(parse(over) == ZwaveParse::Damaged);
    CHECK(parse("ZWB1 t=" + std::string(100000, 'x')) == ZwaveParse::Damaged);
    CHECK(parse(std::string(100000, 'x')) == ZwaveParse::NoMarker);
    CHECK(parse(std::string(5000, 'x') + exact) == ZwaveParse::Valid);
}

static void checkName(const std::string& line, const std::string& expected) {
    ZwaveRecord r;
    CHECK(parse(line, r) == ZwaveParse::Valid);
    CHECK(expected == r.device.name);
}

static void testNames() {
    checkName(ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=%41%22%5c%5C%25"), "A\"\\\\%");
    checkName(ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=Caf%C3%A9%E2%82%AC%F0%9F%92%A1"), "Caf\xC3\xA9\xE2\x82\xAC\xF0\x9F\x92\xA1");
    checkName(ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=a%00b%0A%7F"), "a?b??");
    // Latin-1, a lone continuation, overlong, a surrogate, past Unicode, cut.
    checkName(ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=%E9a%80%C0%AF%ED%A0%80"), "?a??????");
    checkName(ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=%F4%90%80%80%E0%80%80%E2%82"), "?????????");
    // 39 characters and a two-byte one: cut in front of it.
    checkName(ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa%C3%A9b"), std::string(39, 'a'));
    checkName(ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name="), "");
    checkName(ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=-"), "");
    checkName(ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=a=b"), "a=b");
    for (const std::string& line : {
             ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=a%"),
             ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=a%2"),
             ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=a%2G"),
             ZR("t=dev n=5 k=lock ch=1 sec=s0 ok=1 nr=1 name=a%2 zone=0")}) {
        CHECK(parse(line) == ZwaveParse::Partial);
    }
}

static void testFields() {
    ZwaveRecord r;
    // Any order, and fields from a later version.
    CHECK(parse(ZR("src=poll val=1 new=%zz p=on c=0 n=7 t=st x="), r) ==
          ZwaveParse::Valid);
    CHECK(r.state.node == 7 && r.state.source == ZwaveSource::Polled);
    CHECK(parse(ZR("t=scene n=5 x=1")) == ZwaveParse::UnknownType);
    CHECK(parse(ZR("t=dev n=5 k=switch ch=3 sec=s0 ok=1 zone=0 ctl=0 nr=3 name=A"), r) ==
          ZwaveParse::Valid && !r.device.controllable);
    CHECK(parse(ZR("t=dev n=5 k=fan ch=1 sec=s9 ok=- zone=- ctl=1 nr=0 name=A"), r) ==
          ZwaveParse::Valid);
    CHECK(r.device.kind == ZwaveKind::Other &&
          r.device.security == ZwaveSecurity::Unknown &&
          r.device.reachable == ZwaveReachable::Unknown &&
          r.device.zone == kZwaveZoneUnknown && r.device.controllable);
    CHECK(parse(ZR("t=st n=5 c=0 p=power val=12.5 src=new"), r) ==
          ZwaveParse::Valid && r.state.property == P::Unknown &&
          r.state.value == kZwaveUnknown &&
          r.state.source == ZwaveSource::Old);
    CHECK(parse(ZR("t=end of=232 cnt=2 next=0 boot=1 up=2 push=0 lq=65535"), r) ==
          ZwaveParse::Valid && r.end.node == 232 && !r.end.push &&
          r.end.lastSequence == 65535);
    CHECK(parse(ZR("t=del n=5 q=65535"), r) == ZwaveParse::Valid &&
          r.type == ZwaveRecordType::Removed && r.removed.node == 5 &&
          r.sequence == 65535);
    // Without set a build is status only.
    CHECK(parse(ZR("t=hello v=1 build=1 boot=4294967295 up=0 dev=0"), r) ==
          ZwaveParse::Valid && r.hello.boot == 4294967295u &&
          !r.hello.control);
    CHECK(parse(ZR("t=ack id=- r=no e=args"), r) == ZwaveParse::Valid &&
          r.reply.id == 0 && r.reply.reason == ZwaveReason::Arguments);
    CHECK(parse(ZR("t=ack id=65535 r=no e=later"), r) == ZwaveParse::Valid &&
          r.reply.id == 65535 && r.reply.reason == ZwaveReason::Unknown);
    CHECK(parse(ZR("t=res id=7 r=time"), r) == ZwaveParse::Valid &&
          r.reply.reply == ZwaveReply::Time);
    CHECK(parse(ZR("t=res id=7 r=fail"), r) == ZwaveParse::Valid &&
          r.reply.reply == ZwaveReply::Fail);
    CHECK(parse(ZR("t=cap n=8 c=0 p=mode vals=dry,aux"), r) ==
          ZwaveParse::Valid && r.capability.values == 1 << kZwaveModeAux);
    CHECK(parse(ZR("t=cap n=8 c=0 p=heat min=- max=30.5 step=-"), r) ==
          ZwaveParse::Valid && r.capability.minimum == kZwaveUnknown &&
          r.capability.maximum == 305 && r.capability.step == kZwaveUnknown);
    CHECK(parse(ZR("t=cap n=8 c=0 p=humidity vals=1"), r) ==
          ZwaveParse::Valid && r.capability.property == P::Unknown);

    for (const std::string& line : {
             // Missing.
             ZR("n=5 c=0 p=on val=1 src=rep"),
             ZR("t=st c=0 p=on val=1 src=rep"),
             ZR("t=hello v=1 build=1 boot=1 dev=0"),
             ZR("t=hello v=1 build=1 up=1 dev=0"),
             ZR("t=end of=list cnt=3 next=0 boot=1 up=2 push=1"),
             ZR("t=end of=list cnt=3 boot=1 up=2 push=1 lq=0"),
             ZR("t=end cnt=3 next=0 boot=1 up=2 push=1 lq=0"),
             ZR("t=push on=1"),
             ZR("t=del n=5"),
             ZR("t=ack r=ok"),
             ZR("t=ack id=5"),
             // Twice.
             ZR("t=st n=5 n=6 c=0 p=on val=1 src=rep"),
             ZR("t=st n=5 c=0 p=on val=1 val=1 src=rep"),
             ZR("t=st t=dev n=5 c=0 p=on val=1 src=rep"),
             // Out of range or not a number.
             ZR("t=st n=0 c=0 p=on val=1 src=rep"),
             ZR("t=st n=233 c=0 p=on val=1 src=rep"),
             ZR("t=st n=261 c=0 p=on val=1 src=rep"),
             ZR("t=st n=4294967301 c=0 p=on val=1 src=rep"),
             ZR("t=st n=-5 c=0 p=on val=1 src=rep"),
             ZR("t=st n=0x5 c=0 p=on val=1 src=rep"),
             ZR("t=st n=5 c=0 p=on val=1 src=rep q=0"),
             ZR("t=st n=5 c=0 p=on val=1 src=rep q=65536"),
             ZR("t=hello v=1 build=1 boot=4294967296 up=1 dev=0"),
             ZR("t=hello v=1 build=1 boot=1 up=1 set=2 dev=0"),
             ZR("t=end of=list cnt=65536 next=0 boot=1 up=2 push=1 lq=0"),
             ZR("t=end of=0 cnt=1 next=0 boot=1 up=2 push=1 lq=0"),
             ZR("t=end of=list cnt=1 next=233 boot=1 up=2 push=1 lq=0"),
             ZR("t=ack id=65536 r=ok"),
             ZR("t=ack id=5 r=fail"),
             ZR("t=res id=5 r=no"),
             // Broken syntax.
             ZR("t=st  n=5 c=0 p=on val=1 src=rep"),
             ZR("t=st n=5 c=0 p=on val=1 src=rep "),
             ZR("t=st n=5 junk c=0 p=on val=1 src=rep"),
             ZR("t=st =5 n=5 c=0 p=on val=1 src=rep"),
             ZR("t=st n=5	c=0 p=on val=1 src=rep"),
             ZR("")}) {
        const ZwaveParse result = parse(line);
        if (result != ZwaveParse::Malformed) printf("  %s\n", line.c_str());
        CHECK(result == ZwaveParse::Malformed);
    }

    // These say which device they are about, so they count, and only what is
    // wrong is unknown.
    for (const std::string& line : {
             ZR("t=st n=5 p=on val=1 src=rep"),
             ZR("t=st n=5 c=0 val=1 src=rep"),
             ZR("t=st n=5 c=0 p=on src=rep"),
             ZR("t=st n=5 c=0 p=on val= src=rep"),
             ZR("t=st n=5 c=0 p=on val=1"),
             ZR("t=dev n=5 k=switch sec=s0 ok=1 zone=0 nr=1 name=A"),
             ZR("t=dev n=5 k=switch ch=1 sec=s0 ok=1 zone=0 name=A"),
             ZR("t=dev n=5 k=switch ch=1 sec=s0 ok=1 zone=0 nr=1"),
             ZR("t=cap n=8 c=0 p=mode"),
             ZR("t=cap n=8 c=0 p=heat min=1.0 max=2.0"),
             ZR("t=st n=5 c=128 p=on val=1 src=rep"),
             ZR("t=st n=5 c=0 p=on val=2 src=rep"),
             ZR("t=st n=5 c=0 p=on val=on src=rep"),
             ZR("t=st n=5 c=0 p=level val=100 src=rep"),
             ZR("t=st n=5 c=0 p=bat val=101 src=rep"),
             ZR("t=st n=5 c=0 p=bat val=-1 src=rep"),
             ZR("t=st n=5 c=0 p=temp val=1000 src=rep"),
             ZR("t=st n=5 c=0 p=temp val=21.55 src=rep"),
             ZR("t=st n=5 c=0 p=temp val=.5 src=rep"),
             ZR("t=st n=5 c=0 p=temp val=-- src=rep"),
             ZR("t=dev n=5 k=switch ch=0 sec=s0 ok=1 zone=0 nr=1 name=A"),
             ZR("t=dev n=5 k=switch ch=1 sec=s0 ok=2 zone=0 nr=1 name=A"),
             ZR("t=dev n=5 k=switch ch=1 sec=s0 ok=1 zone=255 nr=1 name=A"),
             ZR("t=cap n=8 c=0 p=heat min=9.0 max=2.0 step=1.0"),
             ZR("t=cap n=8 c=0 p=heat min=1.0 max=2.0 step=0.0"),
             ZR("t=cap n=8 c=0 p=mode vals=off,,cool"),
             ZR("t=cap n=8 c=0 p=mode vals=off,")}) {
        const ZwaveParse result = parse(line, r);
        if (result != ZwaveParse::Partial) printf("  %s\n", line.c_str());
        CHECK(result == ZwaveParse::Partial);
        if (r.type == ZwaveRecordType::State) {
            CHECK(r.state.node == 5 &&
                  (r.state.value == kZwaveUnknown ||
                   r.state.property == P::Unknown ||
                   r.state.source == ZwaveSource::Old));
        }
    }
    CHECK(parse(ZR("t=dev n=5 k=lock ch=0 sec=s0 ok=2 zone=255 nr=-1 name=%2"),
                r) == ZwaveParse::Partial);
    CHECK(r.device.kind == ZwaveKind::Lock && r.device.channels == 1 &&
          !r.device.controllable && r.device.zone == kZwaveZoneUnknown &&
          r.device.reachable == ZwaveReachable::Unknown &&
          r.device.recordCount == kZwaveCountUnknown &&
          r.device.name[0] == '\0');
    CHECK(parse(ZR("t=cap n=8 c=0 p=heat min=1.0 max=2.0 step=0.0"), r) ==
          ZwaveParse::Partial);
    CHECK(r.capability.minimum == 10 && r.capability.maximum == 20 &&
          r.capability.step == kZwaveUnknown);
}

static void testValues() {
    const struct {
        std::string line;
        P property;
        int16_t value;
        const char* text;
    } cases[] = {
        {ZR("t=st n=8 c=0 p=temp val=21.5 src=rep"), P::Temperature, 215, "21.5"},
        {ZR("t=st n=8 c=0 p=temp val=-0.5 src=rep"), P::Temperature, -5, "-0.5"},
        {ZR("t=st n=8 c=0 p=heat val=70 src=rep"), P::Heat, 700, "70.0"},
        {ZR("t=st n=8 c=0 p=unit val=C src=rep"), P::Unit, kZwaveCelsius, "C"},
        {ZR("t=st n=8 c=0 p=mode val=aux src=rep"), P::Mode, kZwaveModeAux, "aux"},
        {ZR("t=st n=8 c=0 p=fan val=circ src=rep"), P::Fan, kZwaveFanCirculate, "circ"},
        {ZR("t=st n=8 c=0 p=lock val=jammed src=rep"), P::Lock, kZwaveJammed, "jammed"},
        {ZR("t=st n=8 c=0 p=lock val=unlocked src=rep"), P::Lock, kZwaveUnlocked, "unlocked"},
        {ZR("t=st n=8 c=0 p=bat val=low src=rep"), P::Battery, kZwaveBatteryLow, "low"},
        {ZR("t=st n=8 c=0 p=bat val=100 src=rep"), P::Battery, 100, "100"},
        {ZR("t=st n=8 c=0 p=level val=99 src=rep"), P::Level, 99, "99"},
        // Unknown never reads as a real value.
        {ZR("t=st n=8 c=0 p=lock val=- src=rep"), P::Lock, kZwaveUnknown, nullptr},
        {ZR("t=st n=8 c=0 p=temp val=- src=rep"), P::Temperature, kZwaveUnknown, nullptr},
        {ZR("t=st n=8 c=0 p=bat val=- src=rep"), P::Battery, kZwaveUnknown, nullptr},
        {ZR("t=st n=8 c=0 p=mode val=dry src=rep"), P::Mode, kZwaveUnknown, nullptr},
    };
    for (const auto& test : cases) {
        ZwaveRecord r;
        CHECK(parse(test.line, r) == ZwaveParse::Valid);
        CHECK(r.state.property == test.property && r.state.value == test.value);
        char text[12];
        CHECK(zwaveValueText(test.property, r.state.value, text,
                             sizeof(text)) == (test.text != nullptr));
        CHECK(strcmp(text, test.text == nullptr ? "" : test.text) == 0);
        int16_t back = 0;
        if (test.text != nullptr) {
            CHECK(parseZwaveValue(test.text, test.property, back) &&
                  back == test.value);
        }
    }
    char small[4];
    CHECK(!zwaveValueText(P::Temperature, 215, small, sizeof(small)));
    CHECK(!zwaveValueText(P::On, 1, small, 0));
    int16_t value;
    for (const char* text : {"", "-", "open", "Locked", "locked ", "locked\n1"}) {
        CHECK(!parseZwaveValue(text, P::Lock, value));
    }
    P property;
    CHECK(parseZwaveProperty("heat", property) && property == P::Heat);
    CHECK(!parseZwaveProperty("unknown", property) &&
          !parseZwaveProperty("", property));
    CHECK(strcmp(zwaveWord(P::Battery), "bat") == 0);
    CHECK(strcmp(zwaveWord(P::Unknown), "unknown") == 0);
    CHECK(strcmp(zwaveWord(ZwaveKind::Thermostat), "thermostat") == 0);
    CHECK(strcmp(zwaveWord(ZwaveSecurity::S2Access), "s2c") == 0);
    CHECK(strcmp(zwaveWord(ZwaveSource::Old), "old") == 0);
    CHECK(strcmp(zwaveWord(ZwaveReason::Late), "late") == 0);
    CHECK(strcmp(zwaveWord(ZwaveReply::Time), "time") == 0);
}

// Damaged input must never read or write out of bounds, whatever it does to
// the table. The sanitizer does the checking.
static void testNoise() {
    srand(1);
    std::vector<std::string> lines = kPage1;
    lines.insert(lines.end(), kPage2.begin(), kPage2.end());
    for (const char* line : {kHello, kPushOn, kEnd1, kEnd2, kPushed1}) {
        lines.push_back(line);
    }
    int accepted = 0;
    int wrong = 0;
    ZwaveDevices table;
    feed(table, kHello);
    for (int round = 0; round < 200000; ++round) {
        const std::string original = lines[rand() % lines.size()];
        std::string line = original;
        const int changes = 1 + rand() % 3;
        for (int change = 0; change < changes && !line.empty(); ++change) {
            const size_t at = rand() % line.size();
            switch (rand() % 4) {
                case 0: line[at] = static_cast<char>(rand()); break;
                case 1: line.erase(at, 1 + rand() % 20); break;
                case 2: line.insert(at, "[0:04:25.16] task: text"); break;
                default: line.resize(at); break;
            }
        }
        for (const Parsed& parsed : parseAll(line)) {
            if (parsed.result != ZwaveParse::Valid) continue;
            ++accepted;
            if (line.find(original) == std::string::npos) ++wrong;
            table.apply(parsed.record, round);
        }
        const ZwaveStep step = table.nextStep();
        table.begin(step, round);
        table.checkTimeout(round);
    }
    printf("  noise: %d records accepted, %d of them changed\n", accepted,
           wrong);
    // 16 bits let one in 65536 through.
    CHECK(wrong < 20);
    // Anything at all with a good checksum, applied in any order.
    for (int round = 0; round < 200000; ++round) {
        ZwaveRecord record{};
        record.type = static_cast<ZwaveRecordType>(1 + rand() % 6);
        record.sequence = static_cast<uint16_t>(rand() % 3 ? 0 : 1 + rand());
        const uint8_t node = static_cast<uint8_t>(1 + rand() % 60);
        switch (record.type) {
            case ZwaveRecordType::Device:
                record.device = deviceRecord(node, static_cast<ZwaveKind>(
                                                       rand() % 6)).device;
                record.device.channels = static_cast<uint8_t>(1 + rand() % 3);
                record.device.recordCount = static_cast<uint16_t>(rand() % 4);
                break;
            case ZwaveRecordType::Capability:
                record.capability.node = node;
                record.capability.property = static_cast<P>(rand() % 12);
                break;
            case ZwaveRecordType::State:
                record.state = {node, static_cast<uint8_t>(rand() % 4),
                                static_cast<P>(rand() % 12), ZwaveSource::Old,
                                static_cast<int16_t>(rand() % 3)};
                break;
            case ZwaveRecordType::Removed:
                record.removed.node = node;
                break;
            case ZwaveRecordType::End:
                record = endRecord(static_cast<uint16_t>(rand() % 8),
                                   static_cast<uint8_t>(rand() % 60),
                                   rand() % 2 ? node : 0);
                record.end.boot = rand() % 50 ? 37 : 38;
                break;
            default: break;
        }
        table.apply(record, round);
        table.begin(table.nextStep(), round);
        if (rand() % 20 == 0) table.checkTimeout(round + 10000);
        if (rand() % 500 == 0) table.requestList();
        if (rand() % 3 == 0) table.popTransition();
        if (rand() % 9 == 0) table.popRemoved();
    }
    for (int round = 0; round < 100000; ++round) {
        std::string line = "ZWB1 ";
        const int length = rand() % 200;
        for (int index = 0; index < length; ++index) {
            line += static_cast<char>(rand());
        }
        CHECK(!parseAll(line).empty());
    }
}

// ---- Device table ----

static void testHello() {
    ZwaveDevices table;
    CHECK(!table.ready() && wants(table, Step::None));
    CHECK(feed(table, kPage1[0]) == Outcome::Ignored);
    CHECK(feed(table, kEnd1) == Outcome::Ignored);
    CHECK(table.findDevice(5) == nullptr && table.deviceAt(0) == nullptr &&
          table.valueAt(0) == nullptr &&
          table.findCapability(30, 0, P::Mode) == nullptr);
    table.begin({Step::List, 1}, 0);
    table.requestList();
    table.markAllForRepublish();
    table.popTransition();
    table.popRemoved();
    uint32_t uptime;
    CHECK(!table.waiting() && !table.checkTimeout(99999) &&
          !table.uptime(0, uptime));

    failAllocation = true;
    CHECK(feed(table, kHello) == Outcome::NoMemory && !table.ready());
    failAllocation = false;
    CHECK(feed(table, kHello) == Outcome::Resync && table.ready());
    CHECK(feed(table, kHello) == Outcome::Applied);
    take(table, Step::Push);
    feed(table, kPushOn);
    readList(table);
    CHECK(table.listKnown() && wants(table, Step::None));

    // A restart: push and list again, and keep the values until then.
    CHECK(feed(table, ZR("t=hello v=1 build=20010 boot=38 up=3 dev=6")) ==
          Outcome::Resync);
    CHECK(!table.listKnown() && table.deviceCount() == 6 &&
          valueOf(table, 5, 0, P::On) == 0);
    take(table, Step::Push);
    CHECK(table.checkTimeout(5000));  // No answer: go on with the list.
    CHECK(wants(table, Step::List, 1));
    table.release();
    CHECK(!table.ready() && table.deviceCount() == 0);
    CHECK(feed(table, kHello) == Outcome::Resync);
}

static void testFullList() {
    ZwaveDevices table;
    start(table);
    CHECK(table.deviceCount() == 6 && table.listCount() == 1);
    CHECK(valueOf(table, 5, 0, P::On) == 0);
    CHECK(valueOf(table, 6, 0, P::Level) == 45);
    CHECK(valueOf(table, 9, 0, P::Lock) == kZwaveLocked);
    CHECK(valueOf(table, 9, 0, P::Battery) == 80);
    CHECK(valueOf(table, 14, 0, P::Open) == kZwaveUnknown);
    CHECK(valueOf(table, 20, 1, P::On) == 0);
    CHECK(valueOf(table, 20, 2, P::On) == kZwaveUnknown);
    CHECK(valueOf(table, 30, 0, P::Temperature) == 705);
    CHECK(table.findCapability(30, 0, P::Heat)->maximum == 850);
    CHECK(table.findCapability(30, 0, P::Mode)->values == 7);
    const uint32_t revision = table.revision();
    Transition transition;
    CHECK(!table.peekTransition(transition));
    // The same list again publishes nothing.
    table.requestList();
    readList(table);
    CHECK(table.revision() == revision && table.listCount() == 2);
    table.markAllForRepublish();
    CHECK(table.findDevice(5)->configRevision > revision &&
          table.findDevice(5)->reachableRevision > revision &&
          table.findValue(5, 0, P::On)->revision > revision);
}

static void testGaps() {
    // Every record of the first page lost in turn.
    for (int lost = 0; lost < static_cast<int>(kPage1.size()); ++lost) {
        ZwaveDevices table;
        feed(table, kHello);
        take(table, Step::Push);
        feed(table, kPushOn);
        take(table, Step::List, 1);
        feedPage(table, kPage1, kEnd1, lost);
        ZwaveRecord r;
        parse(kPage1[lost], r);
        if (r.type == ZwaveRecordType::Device) {
            // The dev record is missing: the same page once more.
            CHECK(table.findDevice(r.device.node) == nullptr);
            take(table, Step::List, 1);
            feedPage(table, kPage1, kEnd1);
            take(table, Step::List, 30);
            feedPage(table, kPage2, kEnd2);
            CHECK(table.listKnown() && table.incompleteListCount() == 0);
            CHECK(wants(table, Step::None));
            continue;
        }
        // nr names the device. The rest of the list goes first.
        take(table, Step::List, 30);
        feedPage(table, kPage2, kEnd2);
        CHECK(!table.listKnown() && table.incompleteListCount() == 1);
        take(table, Step::Get, r.state.node);
        // The end of a list given up earlier is not the end of this get.
        feed(table, kEnd2);
        CHECK(table.waiting());
        feed(table, kPage1[lost]);
        table.apply(endRecord(1, 0, r.state.node), 0);
        CHECK(!table.waiting() && table.listKnown() &&
              wants(table, Step::None));
    }

    // Lost again on the second try: go on, then start the list over, but not
    // for ever.
    ZwaveDevices table;
    feed(table, kHello);
    take(table, Step::Push);
    feed(table, kPushOn);
    for (int list = 0; list < 3; ++list) {
        take(table, Step::List, 1);
        feedPage(table, kPage1, kEnd1, 0);
        take(table, Step::List, 1);
        feedPage(table, kPage1, kEnd1, 0);
        take(table, Step::List, 30);
        feedPage(table, kPage2, kEnd2);
        // After the last one the other devices can be used.
        CHECK(table.listKnown() == (list == 2));
    }
    CHECK(table.incompleteListCount() == 3 && table.listCount() == 1 &&
          table.completeListsInRow() == 0);
    // The stray value of node 5 still has no device.
    take(table, Step::Get, 5);
    CHECK(table.checkTimeout(5000) && wants(table, Step::None));
    table.requestList();
    readList(table);
    CHECK(table.listKnown());

    // A property from a later version counts, though it is not stored.
    table.begin({Step::Get, 5}, 0);
    feed(table, ZR("t=dev n=5 k=switch ch=1 sec=s2a ok=1 zone=0 nr=2 name=Porch%20Light"));
    feed(table, kPage1[1]);
    CHECK(feed(table, ZR("t=st n=5 c=0 p=power val=12.5 src=new")) ==
          Outcome::Ignored);
    table.apply(endRecord(3, 0, 5), 0);
    CHECK(wants(table, Step::None));
}

static void testPushedInPage() {
    // A pushed record must not make up for a lost one.
    ZwaveDevices table;
    feed(table, kHello);
    take(table, Step::Push);
    feed(table, kPushOn);
    take(table, Step::List, 1);
    for (int index = 0; index < 12; ++index) {
        if (index == 5) feed(table, kPushed1);
        if (index != 3) feed(table, kPage1[index]);
    }
    feed(table, kEnd1);
    CHECK(valueOf(table, 5, 0, P::On) == 1);
    take(table, Step::List, 30);
    feedPage(table, kPage2, kEnd2);
    CHECK(wants(table, Step::Get, 6));
    // Nor does one that is lost count as a gap in the page.
    ZwaveDevices other;
    feed(other, kHello);
    take(other, Step::Push);
    feed(other, kPushOn);
    take(other, Step::List, 1);
    feed(other, kPage1[0]);
    feed(other, kPage1[1]);
    feed(other, kPushed1);
    for (int index = 2; index < 12; ++index) feed(other, kPage1[index]);
    feed(other, kEnd1);
    take(other, Step::List, 30);
    feedPage(other, kPage2, kEnd2);
    CHECK(other.listKnown() && other.lostPushCount() == 0);
}

static ZwaveRecord pushed(uint16_t sequence, int16_t value = 0) {
    ZwaveRecord record = stateRecord(5, 0, P::On, value);
    record.sequence = sequence;
    return record;
}

static void testSequence() {
    ZwaveDevices table;
    start(table);
    feed(table, kPushed1);
    CHECK(wants(table, Step::None));
    feed(table, kPushed3);
    CHECK(table.lostPushCount() == 1);
    readList(table);  // Asked for right away, and once.
    CHECK(wants(table, Step::None));

    // lq behind is normal, lq ahead is a loss.
    ZwaveRecord end = endRecord(0);
    end.end.lastSequence = 2;
    table.apply(end, 0);
    CHECK(wants(table, Step::None) && table.lostPushCount() == 1);
    end.end.lastSequence = 5;
    table.apply(end, 0);
    CHECK(wants(table, Step::List, 1) && table.lostPushCount() == 3);
    readList(table);

    // Around the end of the range.
    ZwaveDevices wrap;
    feed(wrap, kHello);
    wrap.begin(wrap.nextStep(), 0);
    feed(wrap, ZR("t=push on=1 lq=65533"));  // Only the bridge restarted.
    CHECK(wrap.lostPushCount() == 0);
    take(wrap, Step::List, 1);
    wrap.apply(deviceRecord(5, ZwaveKind::Switch), 0);
    wrap.apply(stateRecord(5, 0, P::On, 0), 0);
    ZwaveRecord wrapEnd = endRecord(2);
    wrapEnd.end.lastSequence = 65533;
    wrap.apply(wrapEnd, 0);
    wrap.apply(pushed(65534), 0);
    wrap.apply(pushed(65535), 0);
    wrap.apply(pushed(1), 0);
    CHECK(wrap.lostPushCount() == 0 && wants(wrap, Step::None));
    wrap.apply(pushed(3), 0);
    CHECK(wrap.lostPushCount() == 1 && wants(wrap, Step::List, 1));

    ZwaveDevices lostAtWrap;
    feed(lostAtWrap, kHello);
    lostAtWrap.apply(pushed(65534), 0);
    lostAtWrap.apply(pushed(1), 0);
    CHECK(lostAtWrap.lostPushCount() == 1);
}

static void testPushOff() {
    ZwaveDevices table;
    feed(table, kHello);
    ZwaveRecord end = endRecord(1);
    end.end.push = false;
    // A panel on which push never stays on: tried, then left alone.
    int pushes = 0;
    int lists = 0;
    for (int guard = 0; guard < 50; ++guard) {
        const ZwaveStep step = table.nextStep();
        if (step.kind == Step::None) break;
        table.begin(step, 0);
        if (step.kind == Step::Push) {
            ++pushes;
            feed(table, ZR("t=push on=0 lq=0"));
        } else {
            ++lists;
            table.apply(deviceRecord(3, ZwaveKind::Switch, 0), 0);
            table.apply(end, 0);
        }
    }
    CHECK(pushes == 3 && lists == 3 && table.listKnown());

    // Push off in the middle: on again, and the list from the start.
    ZwaveDevices other;
    start(other);
    other.requestList();
    take(other, Step::List, 1);
    feed(other, ZR("t=end of=list cnt=12 next=30 boot=37 up=255 push=0 lq=0"));
    take(other, Step::Push);
    feed(other, kPushOn);
    readList(other);
    CHECK(wants(other, Step::None));
}

static void testRestartInEnd() {
    ZwaveDevices table;
    start(table);
    table.requestList();
    take(table, Step::List, 1);
    for (const std::string& line : kPage1) feed(table, line);
    CHECK(feed(table, ZR("t=end of=list cnt=12 next=30 boot=38 up=9 push=0 lq=0")) ==
          Outcome::Resync);
    CHECK(!table.listKnown() && !table.hello().control);
    take(table, Step::Hello);
    CHECK(feed(table, ZR("t=hello v=1 build=20010 boot=38 up=11 set=1 dev=6")) ==
          Outcome::Applied);
    CHECK(table.hello().control);
    take(table, Step::Push);

    // Hello unanswered: still usable, and tried again with the next list.
    ZwaveDevices other;
    start(other);
    feed(other, ZR("t=end of=list cnt=12 next=30 boot=38 up=9 push=0 lq=0"));
    take(other, Step::Hello);
    CHECK(other.checkTimeout(5000));
    take(other, Step::Push);
    other.requestList();
    CHECK(other.checkTimeout(5000));
    CHECK(wants(other, Step::Hello));
}

static void testTimeout() {
    const uint32_t begin = 0xFFFFF000u;  // The clock wraps during the list.
    ZwaveDevices table;
    feed(table, kHello);
    table.begin(table.nextStep(), 0);
    feed(table, kPushOn);
    take(table, Step::List, 1, begin);
    feed(table, kPage1[0], begin + 3000);
    // A pushed record is no sign that the page still goes on.
    feed(table, kPushed1, begin + 7000);
    CHECK(!table.checkTimeout(begin + 7999));
    CHECK(table.checkTimeout(begin + 8000));
    take(table, Step::List, 1);
    feedPage(table, kPage1, kEnd1);
    // The second page never comes: twice, then the list starts over.
    for (int list = 0; list < 3; ++list) {
        for (int attempt = 0; attempt < 2; ++attempt) {
            take(table, Step::List, 30);
            CHECK(table.checkTimeout(5000));
        }
        CHECK(!table.listKnown());
        if (list == 2) break;
        take(table, Step::List, 1);
        feedPage(table, kPage1, kEnd1);
    }
    CHECK(wants(table, Step::None) && table.deviceCount() == 5);
    table.requestList();
    readList(table);
    CHECK(table.listKnown());

    // next must move on.
    table.requestList();
    for (int attempt = 0; attempt < 2; ++attempt) {
        take(table, Step::List, 1);
        for (const std::string& line : kPage1) feed(table, line);
        table.apply(endRecord(12, 1), 0);
    }
    CHECK(table.incompleteListCount() == 4);
    CHECK(wants(table, Step::List, 1));
}

static void shortList(ZwaveDevices& table, bool both, uint16_t count) {
    table.requestList();
    for (int guard = 0; guard < 2; ++guard) {
        if (table.nextStep().kind != Step::List) break;
        table.begin(table.nextStep(), 0);
        table.apply(deviceRecord(3, ZwaveKind::Switch), 0);
        table.apply(stateRecord(3, 0, P::On, 0), 0);
        if (both) {
            table.apply(deviceRecord(4, ZwaveKind::Switch), 0);
            table.apply(stateRecord(4, 0, P::On, 0), 0);
        }
        table.apply(endRecord(count), 0);
        if (count == (both ? 4 : 2)) break;
    }
}

static void testRemoval() {
    uint8_t node = 0;
    uint8_t channel = 99;
    ZwaveDevices table;
    feed(table, kHello);
    table.begin(table.nextStep(), 0);
    feed(table, kPushOn);
    shortList(table, true, 4);
    shortList(table, false, 2);
    CHECK(table.findDevice(4) != nullptr);
    // An incomplete list in between: the two are no longer in a row.
    shortList(table, false, 3);
    shortList(table, false, 2);
    CHECK(table.findDevice(4) != nullptr && !table.peekRemoved(node, channel));
    // A waiting change must not bring the topic back after the removal.
    table.apply(stateRecord(4, 0, P::On, 1), 0);
    table.apply(stateRecord(3, 0, P::On, 1), 0);
    shortList(table, false, 2);
    CHECK(table.findDevice(4) != nullptr);  // The change reset the count.
    const uint32_t revision = table.revision();
    shortList(table, false, 2);
    CHECK(table.findDevice(4) == nullptr && table.deviceCount() == 1);
    CHECK(table.findValue(4, 0, P::On) == nullptr);
    CHECK(table.revision() != revision);
    CHECK(table.peekRemoved(node, channel) && node == 4 && channel == 0);
    table.popRemoved();
    CHECK(!table.peekRemoved(node, channel));
    Transition transition;
    int left = 0;
    while (table.peekTransition(transition)) {
        CHECK(transition.node == 3);
        table.popTransition();
        ++left;
    }
    CHECK(left == 2);  // On, and off again in the list.

    // A restart also breaks the row.
    shortList(table, true, 4);
    shortList(table, false, 2);
    ZwaveRecord hello;
    parse(kHello, hello);
    hello.hello.boot = 36;
    table.apply(hello, 0);
    hello.hello.boot = 37;
    table.apply(hello, 0);
    table.begin(table.nextStep(), 0);
    feed(table, kPushOn);
    shortList(table, false, 2);
    CHECK(table.findDevice(4) != nullptr);
    shortList(table, false, 2);
    CHECK(table.findDevice(4) == nullptr);

    // del works at once, and only for a known device.
    ZwaveDevices other;
    start(other);
    CHECK(feed(other, ZR("t=del n=20 q=1")) == Outcome::Applied);
    CHECK(other.findDevice(20) == nullptr && other.deviceCount() == 5);
    CHECK(other.peekRemoved(node, channel) && node == 20 && channel == 2);
    CHECK(feed(other, ZR("t=del n=20 q=2")) == Outcome::Ignored);
    CHECK(other.lostPushCount() == 0);

    // A value or capability that the device no longer has.
    ZwaveDevices values;
    feed(values, kHello);
    values.begin(values.nextStep(), 0);
    feed(values, kPushOn);
    shortList(values, false, 2);
    values.apply(stateRecord(3, 0, P::Battery, 50), 0);
    ZwaveRecord capability{};
    capability.type = ZwaveRecordType::Capability;
    capability.capability.node = 3;
    capability.capability.property = P::Mode;
    values.apply(capability, 0);
    const uint32_t config = values.findDevice(3)->configRevision;
    shortList(values, false, 2);
    CHECK(valueOf(values, 3, 0, P::Battery) == 50);
    shortList(values, false, 2);
    CHECK(values.findValue(3, 0, P::Battery) == nullptr &&
          values.findCapability(3, 0, P::Mode) == nullptr);
    CHECK(values.findDevice(3)->configRevision != config);
}

static void testReplacement() {
    uint8_t node = 0;
    uint8_t channel = 0;
    ZwaveDevices table;
    start(table);
    feed(table, "ZWB1 t=st n=20 c=2 p=on val=1 src=rep q=1 *06E7");
    CHECK(feed(table, ZR("t=dev n=20 k=lock ch=1 sec=s0 ok=1 zone=0 nr=1 name=B q=2")) ==
          Outcome::Applied);
    CHECK(table.peekRemoved(node, channel) && node == 20 && channel == 2);
    CHECK(table.findDevice(20)->info.kind == ZwaveKind::Lock);
    CHECK(table.findValue(20, 1, P::On) == nullptr &&
          table.findValue(20, 2, P::On) == nullptr);
    Transition transition;
    CHECK(!table.peekTransition(transition));
    CHECK(wants(table, Step::Get, 20));
    table.popRemoved();

    // One relay becomes two: the switch for the whole device goes away.
    feed(table, ZR("t=dev n=5 k=switch ch=2 sec=s2a ok=1 zone=0 nr=2 name=P q=3"));
    CHECK(table.peekRemoved(node, channel) && node == 5 && channel == 0);
    CHECK(feed(table, kPage1[1]) == Outcome::Ignored);
    CHECK(table.findValue(5, 0, P::On) == nullptr);

    // A new name or reachability is not a new device.
    table.popRemoved();
    const ZwaveDevice* hall = table.findDevice(6);
    const uint32_t config = hall->configRevision;
    uint32_t reachable = hall->reachableRevision;
    feed(table, ZR("t=dev n=6 k=dimmer ch=1 sec=s0 ok=0 zone=0 nr=1 name=Hall q=4"));
    CHECK(hall->configRevision == config &&
          hall->reachableRevision != reachable);
    reachable = hall->reachableRevision;
    feed(table, ZR("t=dev n=6 k=dimmer ch=1 sec=s0 ok=0 zone=0 nr=1 name=Attic q=5"));
    CHECK(hall->configRevision != config &&
          hall->reachableRevision == reachable);
    CHECK(!table.peekRemoved(node, channel));
    CHECK(valueOf(table, 6, 0, P::Level) == 45);

    // Changed limits are a new configuration.
    const uint32_t thermostat = table.findDevice(30)->configRevision;
    feed(table, kPage2[3]);
    CHECK(table.findDevice(30)->configRevision == thermostat);
    feed(table, ZR("t=cap n=30 c=0 p=heat min=45.0 max=80.0 step=1.0"));
    CHECK(table.findDevice(30)->configRevision != thermostat);
}

static void testOrder() {
    ZwaveDevices table;
    start(table);
    const int16_t sent[] = {1, 1, 0, kZwaveUnknown, 1};
    for (uint16_t index = 0; index < 5; ++index) {
        table.apply(pushed(index + 1, sent[index]), 0);
    }
    // Replies never touch a value, in any order and however often.
    for (int repeat = 0; repeat < 2; ++repeat) {
        CHECK(feed(table, "ZWB1 t=res id=101 r=ok *4EEC") == Outcome::Ignored);
        CHECK(feed(table, "ZWB1 t=ack id=101 r=ok *F5CA") == Outcome::Ignored);
    }
    CHECK(valueOf(table, 20, 2, P::On) == kZwaveUnknown);
    table.apply(stateRecord(20, 2, P::On, 1), 0);

    // A repeat is not a change; unknown is one.
    const int16_t expected[] = {1, 0, kZwaveUnknown, 1, 1};
    Transition transition;
    uint32_t last = 0;
    for (int index = 0; index < 5; ++index) {
        CHECK(table.peekTransition(transition));
        CHECK(transition.value == expected[index]);
        CHECK(transition.node == (index < 4 ? 5 : 20));
        CHECK(transition.revision > last);
        last = transition.revision;
        table.popTransition();
    }
    CHECK(!table.peekTransition(transition));
    CHECK(table.findValue(20, 2, P::On)->revision == last);

    // Only the source changes: new revision, no transition.
    const uint32_t before = table.findValue(5, 0, P::On)->revision;
    feed(table, ZR("t=st n=5 c=0 p=on val=1 src=old"));
    CHECK(table.findValue(5, 0, P::On)->revision != before);
    CHECK(!table.peekTransition(transition));

    const int extra = 5;
    for (int16_t level = 0; level < ZwaveDevices::kMaxQueuedTransitions + extra;
         ++level) {
        table.apply(stateRecord(6, 0, P::Level, level), 0);
    }
    CHECK(table.droppedTransitionCount() == extra);
    int16_t next = extra;  // The oldest ones are lost, the order is kept.
    while (table.peekTransition(transition)) {
        CHECK(transition.value == next++);
        table.popTransition();
    }
    CHECK(next == ZwaveDevices::kMaxQueuedTransitions + extra);
}

static void testTableFull() {
    ZwaveDevices table;
    feed(table, kHello);
    table.begin(table.nextStep(), 0);
    feed(table, kPushOn);
    take(table, Step::List, 1);
    for (uint8_t node = 1; node <= ZwaveDevices::kMaxDevices; ++node) {
        CHECK(table.apply(deviceRecord(node, ZwaveKind::Switch), 0) ==
              Outcome::Applied);
        CHECK(table.apply(stateRecord(node, 0, P::On, 0), 0) ==
              Outcome::Applied);
    }
    CHECK(table.apply(deviceRecord(200, ZwaveKind::Switch), 0) == Outcome::Full);
    CHECK(table.apply(stateRecord(200, 0, P::On, 0), 0) == Outcome::Full);
    CHECK(table.rejectedCount() == 2);
    CHECK(table.deviceCount() == ZwaveDevices::kMaxDevices);
    // Received but without room is not a gap; asking again would not help.
    table.apply(endRecord(2 * ZwaveDevices::kMaxDevices + 2), 0);
    CHECK(table.listKnown() && wants(table, Step::None));
    // Known devices still work.
    CHECK(table.apply(stateRecord(1, 0, P::On, 1), 0) == Outcome::Applied);

    int stored = ZwaveDevices::kMaxDevices;
    for (uint8_t channel = 1; channel <= kZwaveMaxChannel; ++channel) {
        const Outcome outcome =
            table.apply(stateRecord(1, channel, P::On, 0), 0);
        CHECK(outcome == (stored < ZwaveDevices::kMaxValues ? Outcome::Applied
                                                            : Outcome::Full));
        if (outcome == Outcome::Applied) ++stored;
    }
    CHECK(stored == ZwaveDevices::kMaxValues);
    CHECK(table.apply(stateRecord(1, 0, P::On, 0), 0) == Outcome::Applied);
    int capabilities = 0;
    for (uint8_t channel = 0; channel < 100; ++channel) {
        ZwaveRecord capability{};
        capability.type = ZwaveRecordType::Capability;
        capability.capability.node = 2;
        capability.capability.channel = channel;
        capability.capability.property = P::Mode;
        if (table.apply(capability, 0) == Outcome::Applied) ++capabilities;
    }
    CHECK(capabilities == ZwaveDevices::kMaxCapabilities);
    // Two lists without them make room again.
    for (int repeat = 0; repeat < 2; ++repeat) {
        table.requestList();
        take(table, Step::List, 1);
        table.apply(endRecord(0), 0);
    }
    CHECK(table.deviceCount() == 0);
    CHECK(table.apply(deviceRecord(200, ZwaveKind::Switch), 0) ==
          Outcome::Applied);
    int removed = 0;
    uint8_t node;
    uint8_t channel;
    while (table.peekRemoved(node, channel)) {
        table.popRemoved();
        ++removed;
    }
    CHECK(removed == ZwaveDevices::kMaxDevices);
}

static void testValueBeforeDevice() {
    ZwaveDevices table;
    start(table);
    feed(table, ZR("t=st n=7 c=0 p=on val=1 src=rep q=1"));
    CHECK(table.findDevice(7) == nullptr && table.deviceCount() == 6);
    CHECK(table.findValue(7, 0, P::On) == nullptr);
    take(table, Step::Get, 7);
    table.apply(deviceRecord(7, ZwaveKind::Switch), 0);
    // Another device's record does not belong to this get.
    feed(table, kOn);
    table.apply(stateRecord(7, 0, P::On, 1), 0);
    table.apply(endRecord(2, 0, 7), 0);
    CHECK(valueOf(table, 7, 0, P::On) == 1 && wants(table, Step::None));
}

// ---- Commands ----

static char command[kZwaveCommandSize];

static ZwaveCheck set(const ZwaveDevices& table, uint8_t node, uint8_t channel,
                      P property, int16_t value, uint16_t id = 1,
                      uint32_t now = 0) {
    memset(command, 'x', sizeof(command));
    const ZwaveCheck check =
        buildZwaveSet(table, now, id, node, channel, property, value, command);
    CHECK((check == ZwaveCheck::Ok) == (command[0] != '\0'));
    return check;
}

static void testSteps() {
    CHECK(buildZwaveStep(kZwaveHelloStep, command) &&
          strcmp(command, "zwb_hello") == 0);
    CHECK(buildZwaveStep({Step::Push, 0}, command) &&
          strcmp(command, "zwb_push 1") == 0);
    CHECK(buildZwaveStep({Step::List, 30}, command) &&
          strcmp(command, "zwb_list 30") == 0);
    CHECK(buildZwaveStep({Step::Get, 232}, command) &&
          strcmp(command, "zwb_get 232") == 0);
    for (const ZwaveStep& step : {ZwaveStep{Step::None, 0},
                                  ZwaveStep{Step::List, 0},
                                  ZwaveStep{Step::Get, 233}}) {
        CHECK(!buildZwaveStep(step, command) && command[0] == '\0');
    }
}

static void testSet() {
    ZwaveDevices table;
    CHECK(set(table, 5, 0, P::On, 1) == ZwaveCheck::NotReady);
    feed(table, kHello);
    CHECK(set(table, 5, 0, P::On, 1) == ZwaveCheck::NotReady);
    table.begin(table.nextStep(), 0);
    feed(table, kPushOn);
    readList(table);  // Ends with up=257 at time 0.

    // The lines of the interface document.
    CHECK(set(table, 20, 2, P::On, 1, 101, 5000) == ZwaveCheck::Ok);
    CHECK(strcmp(command, "zwb_set 101 20 2 on 1 272 *7806") == 0);
    CHECK(set(table, 20, 2, P::On, 1, 101, 5999) == ZwaveCheck::Ok);
    CHECK(strcmp(command, "zwb_set 101 20 2 on 1 272 *7806") == 0);
    CHECK(set(table, 9, 0, P::Lock, kZwaveUnlocked, 103, 33000) ==
          ZwaveCheck::Ok);
    CHECK(strcmp(command, "zwb_set 103 9 0 lock unlocked 300 *6DE7") == 0);
    CHECK(set(table, 9, 0, P::Lock, kZwaveLocked, 101, 43000) ==
          ZwaveCheck::Ok);
    CHECK(strcmp(command, "zwb_set 101 9 0 lock locked 310 *9E3C") == 0);
    // Relay 9 is refused here already; with such a relay the line is right.
    CHECK(set(table, 20, 9, P::On, 1, 102, 23000) == ZwaveCheck::Node);
    table.apply(stateRecord(20, 9, P::On, 0), 0);
    CHECK(set(table, 20, 9, P::On, 1, 102, 23000) == ZwaveCheck::Ok);
    CHECK(strcmp(command, "zwb_set 102 20 9 on 1 290 *63EA") == 0);

    CHECK(set(table, 5, 0, P::On, 1, 0) == ZwaveCheck::Id);
    CHECK(set(table, 5, 0, P::On, 1, 60000) == ZwaveCheck::Id);
    CHECK(set(table, 5, 0, P::On, 1, 59999) == ZwaveCheck::Ok);
    CHECK(set(table, 0, 0, P::On, 1) == ZwaveCheck::Node);
    CHECK(set(table, 99, 0, P::On, 1) == ZwaveCheck::Node);
    CHECK(set(table, 255, 0, P::On, 1) == ZwaveCheck::Node);
    CHECK(set(table, 5, 1, P::On, 1) == ZwaveCheck::Node);
    // No switch for all relays together.
    CHECK(set(table, 20, 0, P::On, 1) == ZwaveCheck::Property);
    CHECK(set(table, 5, 0, P::Level, 1) == ZwaveCheck::Property);
    // That is only about relays.
    feed(table, ZR("t=dev n=30 k=thermostat ch=2 sec=s2a ok=1 zone=0 nr=10 name=Living"));
    feed(table, ZR("t=cap n=30 c=0 p=mode vals=off,heat"));
    feed(table, ZR("t=cap n=30 c=0 p=heat min=45.0 max=85.0 step=1.0"));
    CHECK(set(table, 30, 0, P::Mode, kZwaveModeHeat) == ZwaveCheck::Ok);
    CHECK(set(table, 30, 0, P::Heat, 700) == ZwaveCheck::Ok);
    CHECK(set(table, 30, 1, P::Heat, 700) == ZwaveCheck::Node);
    feed(table, kPage2[0]);
    feedPage(table, kPage2, kEnd2);
    CHECK(set(table, 6, 0, P::On, 1) == ZwaveCheck::Property);
    CHECK(set(table, 9, 0, P::Battery, 1) == ZwaveCheck::Property);
    CHECK(set(table, 14, 0, P::Open, 1) == ZwaveCheck::Property);
    CHECK(set(table, 30, 0, P::Temperature, 700) == ZwaveCheck::Property);
    CHECK(set(table, 5, 0, P::Unknown, 1) == ZwaveCheck::Property);

    for (int16_t value : {int16_t(-1), int16_t(2), kZwaveUnknown}) {
        CHECK(set(table, 5, 0, P::On, value) == ZwaveCheck::Value);
    }
    CHECK(set(table, 6, 0, P::Level, 0) == ZwaveCheck::Ok);
    CHECK(set(table, 6, 0, P::Level, 99) == ZwaveCheck::Ok);
    for (int16_t value : {int16_t(-1), int16_t(100), kZwaveUnknown}) {
        CHECK(set(table, 6, 0, P::Level, value) == ZwaveCheck::Value);
    }
    for (int16_t value : {int16_t(kZwaveJammed), int16_t(3), kZwaveUnknown}) {
        CHECK(set(table, 9, 0, P::Lock, value) == ZwaveCheck::Value);
    }

    // What this thermostat supports.
    CHECK(set(table, 30, 0, P::Mode, kZwaveModeCool) == ZwaveCheck::Ok);
    CHECK(strstr(command, "zwb_set 1 30 0 mode cool 267 *") == command);
    for (int16_t value : {int16_t(kZwaveModeAuto), int16_t(kZwaveModeAux),
                          int16_t(8), int16_t(32), int16_t(-1), kZwaveUnknown}) {
        CHECK(set(table, 30, 0, P::Mode, value) == ZwaveCheck::Value);
    }
    CHECK(set(table, 30, 0, P::Fan, kZwaveFanOn) == ZwaveCheck::Ok);
    CHECK(set(table, 30, 0, P::Fan, kZwaveFanCirculate) == ZwaveCheck::Value);
    CHECK(set(table, 30, 0, P::Heat, 450) == ZwaveCheck::Ok);
    CHECK(strstr(command, "zwb_set 1 30 0 heat 45.0 267 *") == command);
    CHECK(set(table, 30, 0, P::Heat, 850) == ZwaveCheck::Ok);
    for (int16_t value : {int16_t(440), int16_t(860), int16_t(705),
                          kZwaveUnknown}) {
        CHECK(set(table, 30, 0, P::Heat, value) == ZwaveCheck::Value);
    }
    feed(table, ZR("t=cap n=30 c=0 p=heat min=- max=- step=-"));
    CHECK(set(table, 30, 0, P::Heat, 705) == ZwaveCheck::Ok);
    CHECK(set(table, 30, 0, P::Heat, kZwaveUnknown) == ZwaveCheck::Value);

    // A thermostat that never said what it supports.
    table.apply(deviceRecord(31, ZwaveKind::Thermostat), 0);
    CHECK(set(table, 31, 0, P::Mode, kZwaveModeOff) == ZwaveCheck::Property);
    // Shown only.
    feed(table, ZR("t=dev n=5 k=switch ch=1 sec=s2a ok=1 zone=0 ctl=0 nr=1 name=Porch%20Light"));
    CHECK(set(table, 5, 0, P::On, 1) == ZwaveCheck::Control);

    CHECK(buildZwavePoll(table, 5, command) == ZwaveCheck::Ok &&
          strcmp(command, "zwb_poll 5") == 0);
    CHECK(buildZwavePoll(table, 99, command) == ZwaveCheck::Node &&
          command[0] == '\0');

    // The uptime is too old to work out an expiry time.
    CHECK(set(table, 6, 0, P::Level, 5, 1, 1800001) == ZwaveCheck::Clock);

    // A build that only shows devices.
    feed(table, ZR("t=hello v=1 build=20009 boot=37 up=300 set=0 dev=6"));
    CHECK(set(table, 6, 0, P::Level, 5) == ZwaveCheck::Control);
    CHECK(buildZwavePoll(table, 6, command) == ZwaveCheck::Control);
    feed(table, ZR("t=hello v=1 build=20009 boot=37 up=300 dev=6"));
    CHECK(set(table, 6, 0, P::Level, 5) == ZwaveCheck::Control);
    // And one that restarted: nothing before the new list.
    feed(table, ZR("t=hello v=1 build=20010 boot=38 up=11 set=1 dev=6"));
    CHECK(set(table, 6, 0, P::Level, 5) == ZwaveCheck::NotReady);
    CHECK(strcmp(zwaveWord(ZwaveCheck::Property), "prop") == 0);

    // The longest line fits.
    ZwaveDevices big;
    start(big);
    ZwaveRecord hello;
    parse(kHello, hello);
    hello.hello.uptime = UINT32_MAX - 10;
    big.apply(hello, 0);
    big.apply(deviceRecord(232, ZwaveKind::Lock), 0);
    CHECK(set(big, 232, 0, P::Lock, kZwaveUnlocked, 59999) == ZwaveCheck::Ok);
    CHECK(strstr(command, "zwb_set 59999 232 0 lock unlocked 4294967295 *") ==
              command && strlen(command) == 50);
}

int main() {
    const struct {
        const char* name;
        void (*run)();
    } tests[] = {
        {"crc", testCrc}, {"samples", testSamples}, {"marker", testMarker},
        {"length", testLength}, {"names", testNames}, {"fields", testFields},
        {"values", testValues}, {"noise", testNoise}, {"hello", testHello},
        {"full list", testFullList}, {"gaps", testGaps},
        {"pushed in page", testPushedInPage}, {"sequence", testSequence},
        {"push off", testPushOff}, {"restart in end", testRestartInEnd},
        {"timeout", testTimeout}, {"removal", testRemoval},
        {"replacement", testReplacement}, {"order", testOrder},
        {"table full", testTableFull},
        {"value before device", testValueBeforeDevice},
        {"steps", testSteps}, {"set", testSet},
    };
    for (const auto& test : tests) {
        const int before = failures;
        test.run();
        printf("%s %s\n", failures == before ? "ok    " : "FAILED", test.name);
    }
    printf("%d checks, %d failures\n", checks, failures);
    printf("device %zu, value %zu, capability %zu, transition %zu, "
           "table %zu, object %zu bytes\n",
           sizeof(ZwaveDevice), sizeof(ZwaveValue), sizeof(ZwaveCapability),
           sizeof(Transition), ZwaveDevices::storageSize(),
           sizeof(ZwaveDevices));
    return failures == 0 ? 0 : 1;
}
