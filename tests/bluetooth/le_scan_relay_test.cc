/* Copyright (C) 2026 The Gesher Authors; SPDX-License-Identifier: Apache-2.0 */
// The installed device's LE scan relay (#1026,
// compat/devices/brokered_bluetooth_le_scan.h) on the build host: the report
// and stop frames and their bounds, the system server's frame parser and Feed
// (every scan of a mode gets every report, the last scan's stop lets the
// connection go at once or after its linger, Windows' stop or a broken
// connection ends them all, a second stop is refused, each scan's bound), and
// the host's RelayReports over a scripted watcher and a connection that takes
// a few bytes at a time, stalls, closes or breaks; then both halves joined over
// an in-memory pipe of PIPE_NOWAIT's 4 KiB (also with a linger). Run by
// tools/test_bluetooth_radio_broker.py.
#include "brokered_bluetooth_le_scan.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rb = gesher::devices::bluetooth::radio_broker;
namespace ls = gesher::devices::bluetooth::radio_broker::le_scan;

namespace {

int checks = 0;

void Check(bool ok, const char* msg) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", msg);
    std::exit(1);
  }
  ++checks;
}

constexpr int32_t kRadioOff = static_cast<int32_t>(0x80040201u);  // BluetoothError.RadioNotAvailable
constexpr int32_t kBrokenPipe = static_cast<int32_t>(0x8007006Du);

ls::Report Make(uint64_t address, size_t bytes, uint8_t seed = 0) {
  ls::Report r;
  r.address = address;
  r.address_type = static_cast<uint8_t>(address & 1);
  r.rssi = static_cast<int16_t>(-40 - static_cast<int>(address % 50));
  r.tx_power = address % 3 == 0 ? 127 : static_cast<int16_t>(-8);
  r.flags = static_cast<uint8_t>(address % 8);
  for (size_t i = 0; i < bytes; ++i) r.data.push_back(static_cast<uint8_t>(seed + i * 13));
  return r;
}

bool Same(const ls::Report& a, const ls::Report& b) {
  return a.address == b.address && a.address_type == b.address_type && a.rssi == b.rssi &&
         a.tx_power == b.tx_power && a.flags == b.flags && a.data == b.data;
}

// Feeds bytes to a feed through a parser; false when a frame broke a rule.
bool Deliver(ls::FrameParser& parser, ls::Feed& feed, const std::vector<uint8_t>& bytes) {
  return parser.Feed(bytes.data(), bytes.size(), [&feed](uint32_t type, const uint8_t* p, size_t n) {
    return feed.OnFrame(type, p, n);
  });
}

// A watcher's reports, then (optionally) Windows' stop.
struct Script final : ls::ReportSource {
  std::deque<ls::Report> reports;
  int32_t error = 0;  // set once reports run out
  bool Next(ls::Report* out, int) override {
    if (reports.empty()) return false;
    *out = reports.front();
    reports.pop_front();
    return true;
  }
  int32_t Error() override { return reports.empty() ? error : 0; }
};

// A connection that takes at most `take` bytes a write, with a scripted clock.
struct Io final : ls::HostIo {
  std::vector<uint8_t> written;
  size_t take = SIZE_MAX;
  size_t limit = SIZE_MAX;  // the system server stops taking bytes past this
  bool open = true, broken = false;
  int opens = 0, close_after = -1;  // Open() answers false from this call on
  uint64_t now = 1000;
  bool Open() override {
    ++opens;
    if (close_after >= 0 && opens > close_after) return false;
    return open;
  }
  bool Write(const uint8_t* data, size_t size, size_t* moved) override {
    if (broken) return false;
    size_t n = std::min({size, take, limit - std::min(limit, written.size())});
    written.insert(written.end(), data, data + n);
    *moved = n;
    return true;
  }
  uint64_t NowMs() override { return now; }
  void Pause(int ms) override { now += static_cast<uint64_t>(ms); }
};

// PIPE_NOWAIT's 4 KiB pipe between the host's relay and the system server's reader.
struct Pipe {
  std::mutex mu;
  std::deque<uint8_t> bytes;
  bool host_closed = false, server_closed = false;
  static constexpr size_t kCapacity = 4096;
};

struct PipeIo final : ls::HostIo {
  Pipe& pipe;
  explicit PipeIo(Pipe& p) : pipe(p) {}
  bool Open() override {
    std::lock_guard<std::mutex> lock(pipe.mu);
    return !pipe.server_closed;
  }
  bool Write(const uint8_t* data, size_t size, size_t* moved) override {
    std::lock_guard<std::mutex> lock(pipe.mu);
    if (pipe.server_closed) return false;
    const size_t n = std::min(size, Pipe::kCapacity - pipe.bytes.size());
    pipe.bytes.insert(pipe.bytes.end(), data, data + n);
    *moved = n;
    return true;
  }
  uint64_t NowMs() override {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
  }
  void Pause(int ms) override { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
};

// A watcher whose reports arrive from another thread, as Windows' do.
struct LiveSource final : ls::ReportSource {
  gesher::devices::bluetooth::Queue<ls::Report> queue{ls::kQueueReports};
  std::atomic<int32_t> error{0};
  bool Next(ls::Report* out, int timeoutMs) override { return queue.Pop(out, timeoutMs); }
  int32_t Error() override { return error.load(); }
  void Stop(int32_t why) {
    error.store(why);
    queue.Close();
  }
};

}  // namespace

int main() {
  // --- frames
  {
    ls::Report r = Make(0x00A1B2C3D4E5ull, 3);
    r.address_type = 1;
    r.rssi = -61;
    r.tx_power = 127;
    r.flags = ls::kConnectable | ls::kLegacy;
    r.data = {0x02, 0x01, 0x06};
    std::vector<uint8_t> frame;
    Check(ls::AppendReport(&frame, r), "a report is framed");
    rb::Header h;
    std::memcpy(&h, frame.data(), sizeof(h));
    Check(h.magic == rb::kMagic && h.op_or_status == ls::kReport && h.bytes == ls::kReportHeaderBytes + 3,
          "the report's header");
    const std::vector<uint8_t> payload(frame.begin() + rb::kHeaderBytes, frame.end());
    Check(payload == std::vector<uint8_t>{0x00, 0x00, 0x00, 0xA1, 0xB2, 0xC3, 0xD4, 0xE5, 0x01, 0xFF, 0xC3,
                                          0x00, 0x7F, 0x05, 0x02, 0x01, 0x06},
          "the report's payload (big-endian, RSSI and TX power as i16)");
    ls::Report back;
    Check(ls::DecodeReport(payload.data(), payload.size(), &back) && Same(back, r), "the report decodes");
    ls::Report negative = r;
    negative.tx_power = -20;
    negative.rssi = -127;
    frame.clear();
    Check(ls::AppendReport(&frame, negative) &&
              ls::DecodeReport(frame.data() + rb::kHeaderBytes, frame.size() - rb::kHeaderBytes, &back) &&
              back.tx_power == -20 && back.rssi == -127,
          "negative TX power and RSSI cross");
    ls::Report largest = Make(5, ls::kMaxAdvertisementBytes);
    frame.clear();
    Check(ls::AppendReport(&frame, largest) &&
              ls::DecodeReport(frame.data() + rb::kHeaderBytes, frame.size() - rb::kHeaderBytes, &back) &&
              Same(back, largest),
          "an extended advertisement of 1650 bytes crosses");
    ls::Report empty = Make(6, 0);
    frame.clear();
    Check(ls::AppendReport(&frame, empty) &&
              ls::DecodeReport(frame.data() + rb::kHeaderBytes, frame.size() - rb::kHeaderBytes, &back) &&
              back.data.empty(),
          "a report without data crosses");
    // The host leaves out what breaks the bounds.
    for (ls::Report bad : {Make(7, ls::kMaxAdvertisementBytes + 1), Make(rb::kMaxAddress + 1, 1), Make(8, 1),
                           Make(9, 1)}) {
      if (bad.address == 8) bad.address_type = 2;
      if (bad.address == 9) bad.flags = 8;
      frame.clear();
      Check(!ls::AppendReport(&frame, bad) && frame.empty(),
            "a report past 1650 bytes, a 49-bit address, address type 2 or unknown flags is not sent");
    }
    // The system server refuses what breaks them.
    std::vector<uint8_t> good(payload);
    Check(!ls::DecodeReport(good.data(), ls::kReportHeaderBytes - 1, &back), "a short report is refused");
    std::vector<uint8_t> over(ls::kMaxReportPayload + 1, 0);
    Check(!ls::DecodeReport(over.data(), over.size(), &back), "a report past 1650 bytes of data is refused");
    std::vector<uint8_t> wide(good);
    wide[1] = 1;  // bit 48
    Check(!ls::DecodeReport(wide.data(), wide.size(), &back), "a 49-bit address is refused");
    std::vector<uint8_t> type(good);
    type[8] = 2;
    Check(!ls::DecodeReport(type.data(), type.size(), &back), "address type 2 is refused");
    std::vector<uint8_t> flags(good);
    flags[13] = 8;
    Check(!ls::DecodeReport(flags.data(), flags.size(), &back), "unknown flags are refused");

    frame.clear();
    Check(ls::AppendStopped(&frame, kRadioOff) && frame.size() == rb::kHeaderBytes + 4, "Windows' stop is framed");
    int32_t error = 0;
    Check(ls::DecodeStopped(frame.data() + rb::kHeaderBytes, 4, &error) && error == kRadioOff,
          "the stop carries Windows' error");
    std::vector<uint8_t> none;
    Check(!ls::AppendStopped(&none, 0) && !ls::AppendStopped(&none, 1) && none.empty(),
          "a stop without a failure is not sent");
    const uint8_t zero[4] = {0, 0, 0, 0}, five[5] = {0x80, 0, 0, 1, 0};
    Check(!ls::DecodeStopped(zero, 4, &error) && !ls::DecodeStopped(five, 5, &error) &&
              !ls::DecodeStopped(five, 3, &error),
          "a stop without a failure, or of another size, is refused");
  }

  // --- the parser
  {
    std::vector<uint8_t> bytes;
    std::vector<ls::Report> sent;
    for (uint64_t a = 1; a <= 20; ++a) {
      sent.push_back(Make(a, a * 30 % 200, static_cast<uint8_t>(a)));
      ls::AppendReport(&bytes, sent.back());
    }
    ls::AppendStopped(&bytes, kRadioOff);
    auto feed = std::make_shared<ls::Feed>();
    auto tap = feed->Join();
    ls::FrameParser parser;
    bool ok = true;
    for (uint8_t b : bytes) ok = ok && Deliver(parser, *feed, {b});  // a byte at a time
    Check(ok && parser.Pending() == 0, "frames split at every byte are put together");
    ls::Report r;
    size_t got = 0;
    while (tap->Next(&r, 0)) Check(Same(r, sent[got++]), "reports in order");
    Check(got == sent.size() && tap->Error() == kRadioOff, "every report, then Windows' stop");

    ls::FrameParser bad;
    auto other = std::make_shared<ls::Feed>();
    std::vector<uint8_t> wrong;
    ls::AppendReport(&wrong, Make(1, 1));
    wrong[0] ^= 0xFF;
    Check(!Deliver(bad, *other, wrong), "a header that is not this protocol's ends the connection");
    ls::FrameParser big;
    std::vector<uint8_t> huge;
    ls::AppendHeader(&huge, ls::kReport, ls::kMaxReportPayload + 1);
    Check(!Deliver(big, *other, huge), "a frame past the largest report ends the connection at its header");
    ls::FrameParser unknown;
    std::vector<uint8_t> odd;
    ls::AppendHeader(&odd, 17, 4);
    rb::PutBig32(&odd, 1);
    Check(!Deliver(unknown, *other, odd), "a frame of another type (an RFCOMM credit) ends the connection");
    ls::FrameParser server;
    std::vector<uint8_t> after;
    ls::AppendStopped(&after, kRadioOff);
    ls::AppendReport(&after, Make(2, 2));
    auto ended = std::make_shared<ls::Feed>();
    auto t = ended->Join();
    Check(!Deliver(server, *ended, after) && t->Error() == kRadioOff, "nothing may follow Windows' stop");
    // A second kStopped after the first is refused too, and changes no scan's error.
    ls::FrameParser twice;
    std::vector<uint8_t> stops;
    ls::AppendStopped(&stops, kRadioOff);
    ls::AppendStopped(&stops, kBrokenPipe);
    auto f3 = std::make_shared<ls::Feed>();
    auto t3 = f3->Join();
    Check(!Deliver(twice, *f3, stops) && t3->Error() == kRadioOff && f3->Done() && !f3->Join(),
          "a second kStopped ends the connection; the scans keep the first stop's error");
    const uint8_t again[4] = {0x80, 0x07, 0x00, 0x6D};
    Check(!f3->OnFrame(ls::kStopped, again, 4) && t3->Error() == kRadioOff,
          "a kStopped on its own after the end is refused");
    ls::FrameParser malformed;
    std::vector<uint8_t> frame;
    ls::AppendHeader(&frame, ls::kReport, ls::kReportHeaderBytes - 1);
    frame.resize(frame.size() + ls::kReportHeaderBytes - 1);
    auto f2 = std::make_shared<ls::Feed>();
    Check(!Deliver(malformed, *f2, frame), "a malformed report ends the connection");
  }

  // --- the feed: every scan of the mode, the last scan's stop, the end
  {
    auto feed = std::make_shared<ls::Feed>();
    auto a = feed->Join();
    auto b = feed->Join();
    Check(a && b && feed->taps() == 2 && !feed->Done(), "two scans share the connection");
    std::vector<uint8_t> bytes;
    ls::AppendReport(&bytes, Make(1, 4));
    ls::FrameParser parser;
    Check(Deliver(parser, *feed, bytes), "a report");
    ls::Report r;
    Check(a->Next(&r, 0) && r.address == 1 && b->Next(&r, 0) && r.address == 1 && !a->Next(&r, 0),
          "each scan gets each report once");
    b->Stop();
    b->Stop();
    Check(feed->taps() == 1 && !feed->Done() && b->Error() == 0 && !b->Next(&r, 0),
          "a stopped scan gets no more, and the connection stays for the other");
    bytes.clear();
    ls::AppendReport(&bytes, Make(2, 4));
    Check(Deliver(parser, *feed, bytes) && a->Next(&r, 0) && r.address == 2, "the other still gets reports");
    auto c = feed->Join();
    Check(c && !c->Next(&r, 0), "a scan that joins later gets the reports from then on");
    c.reset();  // dropped without Stop()
    Check(feed->taps() == 1, "a scan dropped leaves the feed");
    a->Stop();
    Check(feed->Done() && feed->taps() == 0 && !feed->Join(),
          "the last scan's stop lets the connection go; no scan joins it after");
    feed->End(kBrokenPipe);
    Check(a->Error() == 0, "the connection's close after the last stop ends no scan");

    // With a linger: the connection outlives its last scan by kLingerMs, and a scan
    // that starts meanwhile takes it up again (scans that cycle keep one host).
    uint64_t clock = 5000;
    auto lingering = std::make_shared<ls::Feed>([&clock] { return clock; }, ls::kLingerMs);
    auto l1 = lingering->Join();
    l1->Stop();
    Check(!lingering->Done() && lingering->taps() == 0, "the last scan's stop keeps the connection for a while");
    bytes.clear();
    ls::AppendReport(&bytes, Make(7, 2));
    ls::FrameParser pl;
    Check(Deliver(pl, *lingering, bytes), "a report with no scan is dropped, not an error");
    clock += ls::kLingerMs - 1;
    auto l2 = lingering->Join();
    Check(l2 && !lingering->Done() && !l2->Next(&r, 0), "a scan that starts within 5 s joins it, with no old report");
    bytes.clear();
    ls::AppendReport(&bytes, Make(8, 2));
    Check(Deliver(pl, *lingering, bytes) && l2->Next(&r, 0) && r.address == 8, "and gets the reports from then on");
    clock += 2;  // past 5 s after the first stop, with the joined scan still running
    bytes.clear();
    ls::AppendReport(&bytes, Make(9, 2));
    Check(!lingering->Done() && lingering->taps() == 1 && l2->Error() == 0 && Deliver(pl, *lingering, bytes) &&
              l2->Next(&r, 0) && r.address == 9,
          "a scan that joined keeps the connection past the first stop's linger, and its reports");
    l2.reset();
    clock += ls::kLingerMs - 1;
    Check(!lingering->Done(), "the linger starts again at the new last stop");
    clock += 1;
    Check(lingering->Done() && !lingering->Join(), "5 s after the last stop the connection goes; no scan joins it");
    lingering->End(kBrokenPipe);
    auto racing = std::make_shared<ls::Feed>([&clock] { return clock; }, ls::kLingerMs);
    auto l3 = racing->Join();
    l3->Stop();
    racing->End(kBrokenPipe);
    Check(racing->Done() && !racing->Join() && l3->Error() == 0,
          "a connection that breaks while it lingers ends no scan and takes no new one");
    auto zero = std::make_shared<ls::Feed>([&clock] { return clock; }, 0);
    zero->Join()->Stop();
    Check(zero->Done(), "a linger of 0 lets the connection go at once");
    auto stopping = std::make_shared<ls::Feed>([&clock] { return clock; }, ls::kLingerMs);
    auto l4 = stopping->Join();
    bytes.clear();
    ls::AppendStopped(&bytes, kRadioOff);
    ls::FrameParser ps;
    Check(Deliver(ps, *stopping, bytes) && stopping->Done() && l4->Error() == kRadioOff && !stopping->Join(),
          "Windows' stop ends a feed with a linger at once");

    // Windows stops the watcher: every scan ends with its error, after its reports.
    auto stopped = std::make_shared<ls::Feed>();
    auto x = stopped->Join();
    auto y = stopped->Join();
    bytes.clear();
    ls::AppendReport(&bytes, Make(3, 1));
    ls::AppendStopped(&bytes, kRadioOff);
    ls::FrameParser p2;
    Check(Deliver(p2, *stopped, bytes) && stopped->Done(), "Windows' stop ends the feed");
    Check(x->Next(&r, 0) && r.address == 3 && !x->Next(&r, 0) && x->Error() == kRadioOff &&
              y->Next(&r, 0) && !y->Next(&r, 1000) && y->Error() == kRadioOff,
          "each scan takes its reports, then ends with Windows' error at once");
    stopped->End(kBrokenPipe);
    Check(x->Error() == kRadioOff, "the connection's close after Windows' stop keeps its error");
    Check(!stopped->Join(), "a feed that ended takes no new scan");

    // The connection breaks.
    auto broken = std::make_shared<ls::Feed>();
    auto z = broken->Join();
    broken->End(kBrokenPipe);
    Check(z->Error() == kBrokenPipe && !z->Next(&r, 0) && broken->Done(), "a broken connection ends the scan");
    auto positive = std::make_shared<ls::Feed>();
    auto w = positive->Join();
    positive->End(0);
    Check(w->Error() == static_cast<int32_t>(0x80004005u), "an end without a failure still ends it with one");

    // Each scan holds at most kQueueReports, the oldest dropped.
    auto bounded = std::make_shared<ls::Feed>();
    auto slow = bounded->Join();
    auto fast = bounded->Join();
    ls::FrameParser p3;
    bool ok = true;
    for (uint64_t i = 1; i <= ls::kQueueReports + 10; ++i) {
      bytes.clear();
      ls::AppendReport(&bytes, Make(i, 0));
      ok = ok && Deliver(p3, *bounded, bytes);
      if (fast->Next(&r, 0)) ok = ok && r.address == i;
    }
    size_t held = 0;
    uint64_t first = 0;
    while (slow->Next(&r, 0)) {
      if (held++ == 0) first = r.address;
    }
    Check(ok && held == ls::kQueueReports && first == 11,
          "a scan that does not take its reports holds 2048, the oldest dropped; the other is not held up");
  }

  // --- the host's relay
  {
    Script watcher;
    for (uint64_t a = 1; a <= 40; ++a) watcher.reports.push_back(Make(a, a * 41 % 300));
    watcher.reports.push_back(Make(41, ls::kMaxAdvertisementBytes + 1));  // left out
    watcher.reports.push_back(Make(42, 2));
    watcher.error = kRadioOff;
    Io io;
    io.take = 7;  // a few bytes at a time
    ls::RelayReports(io, watcher);
    auto feed = std::make_shared<ls::Feed>();
    auto tap = feed->Join();
    ls::FrameParser parser;
    Check(Deliver(parser, *feed, io.written) && parser.Pending() == 0, "the relay's bytes are whole frames");
    ls::Report r;
    uint64_t expect = 1;
    bool ok = true;
    while (tap->Next(&r, 0)) {
      if (expect == 41) ++expect;
      ok = ok && r.address == expect++;
    }
    Check(ok && expect == 43 && tap->Error() == kRadioOff,
          "every report in order but the one past the bound, then Windows' stop, last");

    Script running;
    running.reports.push_back(Make(1, 1));
    Io closing;
    closing.close_after = 3;
    ls::RelayReports(closing, running);  // returns: the system server closed its end
    Check(closing.opens == 4, "the system server's close ends the relay");

    Script more;
    for (int i = 0; i < 5; ++i) more.reports.push_back(Make(static_cast<uint64_t>(i + 1), 100));
    Io breaking;
    breaking.broken = true;
    ls::RelayReports(breaking, more);
    Check(breaking.written.empty(), "a broken connection ends the relay");

    Script stalled;
    stalled.reports.push_back(Make(1, 100));
    Io full;
    full.limit = 10;  // the system server takes nothing more
    ls::RelayReports(full, stalled);
    Check(full.written.size() == 10 && full.now >= 1000 + ls::kStallMs && full.now < 1000 + ls::kStallMs + 100,
          "a system server that takes nothing for 10 s ends the relay");

    Script odd;
    odd.error = 1;
    Io io2;
    ls::RelayReports(io2, odd);
    auto f2 = std::make_shared<ls::Feed>();
    auto t2 = f2->Join();
    ls::FrameParser p2;
    Check(Deliver(p2, *f2, io2.written) && t2->Error() == static_cast<int32_t>(0x80004005u),
          "a stop that reports no failure crosses as E_FAIL");

    // Many small reports go in batches of at most kBatchBytes and a report.
    Script batch;
    for (uint64_t a = 1; a <= 3000; ++a) batch.reports.push_back(Make(a % 1000 + 1, 31));
    batch.error = kRadioOff;
    Io io3;
    ls::RelayReports(io3, batch);
    auto f3 = std::make_shared<ls::Feed>();
    auto t3 = f3->Join();
    ls::FrameParser p3;
    size_t n = 0;
    Check(Deliver(p3, *f3, io3.written), "batched frames");
    while (t3->Next(&r, 0)) ++n;
    Check(n == 2048 && t3->Error() == kRadioOff, "3000 reports relayed (the scan holds the last 2048)");
  }

  // --- both halves over a 4 KiB pipe, with threads
  {
    Pipe pipe;
    LiveSource watcher;
    auto feed = std::make_shared<ls::Feed>();
    auto a = feed->Join();
    auto b = feed->Join();
    std::thread host([&] {
      PipeIo io(pipe);
      ls::RelayReports(io, watcher);
      std::lock_guard<std::mutex> lock(pipe.mu);
      pipe.host_closed = true;
    });
    std::thread reader([&] {
      ls::FrameParser parser;
      int32_t error = kBrokenPipe;
      while (!feed->Done()) {
        std::vector<uint8_t> chunk;
        bool closed = false;
        {
          std::lock_guard<std::mutex> lock(pipe.mu);
          chunk.assign(pipe.bytes.begin(), pipe.bytes.end());
          pipe.bytes.clear();
          closed = pipe.host_closed;
        }
        if (!chunk.empty()) {
          if (!Deliver(parser, *feed, chunk)) {
            error = static_cast<int32_t>(0x8000FFFFu);
            break;
          }
          continue;
        }
        if (closed) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      feed->End(error);
      std::lock_guard<std::mutex> lock(pipe.mu);
      pipe.server_closed = true;
    });
    constexpr uint64_t kReports = 1500;
    std::thread radio([&] {
      for (uint64_t i = 1; i <= kReports; ++i) watcher.queue.Push(Make(i, i % 250));
    });
    ls::Report r;
    uint64_t got_a = 0, got_b = 0;
    bool ordered = true;
    while (got_a < kReports && a->Next(&r, 5000)) ordered = ordered && r.address == ++got_a;
    while (got_b < kReports && b->Next(&r, 5000)) ordered = ordered && r.address == ++got_b;
    radio.join();
    Check(ordered && got_a == kReports && got_b == kReports,
          "1500 reports through 4 KiB of pipe reach both scans, in order");
    a->Stop();
    b->Stop();  // the last: the system server closes its end, the host's relay ends
    reader.join();
    host.join();
    Check(feed->Done() && pipe.server_closed && pipe.host_closed,
          "the last scan's stop closes the connection, which ends the host's relay");

    // Windows stops the watcher while a scan waits: it ends with Windows' error.
    Pipe pipe2;
    LiveSource watcher2;
    auto feed2 = std::make_shared<ls::Feed>();
    auto c = feed2->Join();
    std::thread host2([&] {
      PipeIo io(pipe2);
      ls::RelayReports(io, watcher2);
      std::lock_guard<std::mutex> lock(pipe2.mu);
      pipe2.host_closed = true;
    });
    std::thread reader2([&] {
      ls::FrameParser parser;
      while (!feed2->Done()) {
        std::vector<uint8_t> chunk;
        bool closed = false;
        {
          std::lock_guard<std::mutex> lock(pipe2.mu);
          chunk.assign(pipe2.bytes.begin(), pipe2.bytes.end());
          pipe2.bytes.clear();
          closed = pipe2.host_closed;
        }
        if (!chunk.empty() && !Deliver(parser, *feed2, chunk)) break;
        if (chunk.empty() && closed) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      feed2->End(kBrokenPipe);
      std::lock_guard<std::mutex> lock(pipe2.mu);
      pipe2.server_closed = true;
    });
    watcher2.queue.Push(Make(9, 9));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    watcher2.Stop(kRadioOff);
    const bool first = c->Next(&r, 5000) && r.address == 9;
    const bool ended = !c->Next(&r, 5000);
    host2.join();
    reader2.join();
    Check(first && ended && c->Error() == kRadioOff, "Windows' stop reaches the waiting scan with its error");

    // A linger (200 ms here), with threads: a scan that starts again while the
    // connection lingers takes it up; after the last stop the reader lets it go.
    Pipe pipe3;
    LiveSource watcher3;
    const auto steady = [] {
      return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now().time_since_epoch()).count());
    };
    auto feed3 = std::make_shared<ls::Feed>(steady, 200);
    auto first3 = feed3->Join();
    std::thread host3([&] {
      PipeIo io(pipe3);
      ls::RelayReports(io, watcher3);
      std::lock_guard<std::mutex> lock(pipe3.mu);
      pipe3.host_closed = true;
    });
    std::atomic<uint64_t> released_at{0};
    std::thread reader3([&] {
      ls::FrameParser parser;
      while (!feed3->Done()) {
        std::vector<uint8_t> chunk;
        {
          std::lock_guard<std::mutex> lock(pipe3.mu);
          chunk.assign(pipe3.bytes.begin(), pipe3.bytes.end());
          pipe3.bytes.clear();
        }
        if (!chunk.empty() && !Deliver(parser, *feed3, chunk)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      released_at.store(steady());
      feed3->End(kBrokenPipe);
      std::lock_guard<std::mutex> lock(pipe3.mu);
      pipe3.server_closed = true;
    });
    watcher3.queue.Push(Make(1, 3));
    const bool took = first3->Next(&r, 5000) && r.address == 1;
    first3->Stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto second3 = feed3->Join();
    watcher3.queue.Push(Make(2, 3));
    const bool rejoined = second3 && second3->Next(&r, 5000) && r.address == 2;
    const uint64_t stopped_at = steady();
    second3->Stop();
    reader3.join();
    host3.join();
    Check(took && rejoined && second3->Error() == 0,
          "a scan that starts again within the linger shares the running host");
    Check(released_at.load() >= stopped_at + 200 && released_at.load() < stopped_at + 5000 &&
              pipe3.server_closed && pipe3.host_closed && !feed3->Join(),
          "the linger's end closes the connection, which ends the host's relay");
  }

  std::printf("bluetooth LE scan relay: %d checks passed\n", checks);
  return 0;
}
