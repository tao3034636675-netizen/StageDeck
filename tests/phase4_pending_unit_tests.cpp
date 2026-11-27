#include "app/PendingHandoff.h"

#include <cstdio>
#include <limits>

namespace {
int passed = 0;
int failed = 0;
void expect(bool ok, const char* label) {
    std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
    ok ? ++passed : ++failed;
}
stagedeck::win::WindowJournalEntry entry() {
    stagedeck::win::WindowJournalEntry e{};
    e.hwnd = 41;
    e.pid = 42;
    e.threadId = 43;
    e.processCreateTime = 44;
    e.className = L"SelfCreated";
    return e;
}
using stagedeck::app::PendingHandoff;
void begin(PendingHandoff& p) {
    expect(p.begin(entry(), 7, 2000, 10000, 300), "register complete identity and transaction");
}
void confirm(PendingHandoff& p) {
    begin(p);
    expect(p.confirm(true, 41, 2100), "confirm successful SetForegroundWindow and actual foreground");
}
}

int main() {
    {
        PendingHandoff p;
        expect(!p.active(), "no exception without registration");
        expect(!p.allows(41, 7, true, 2100), "unregistered foreground restores normally");
        begin(p);
        expect(p.active(), "registration becomes active");
        expect(p.deadline() == 12000, "deadline is exactly one second from registration");
        expect(!p.allows(41, 7, true, 2050), "registration alone cannot suppress restoration");
        expect(!p.begin(entry(), 8, 2200, 10000, 301), "cannot overwrite live transaction");
        expect(p.confirm(true, 41, 2100), "confirmed foreground request");
        expect(p.allows(41, 7, true, 11999), "matching target deferred before deadline");
        expect(!p.allows(41, 7, true, 12000), "matching target restores exactly at deadline");
        expect(p.expired(12000), "deadline checked without a foreground event");
        expect(!p.allows(99, 7, true, 2200), "other foreground is never exempt");
        expect(!p.allows(41, 8, true, 2200), "wrong transaction restores");
        expect(!p.allows(41, 7, false, 2200), "identity mismatch restores");
        const auto original = p.clear();
        expect(original && original->pid == 42 && original->processCreateTime == 44,
            "cancellation returns original identity for normal recovery");
        expect(!p.active() && !p.allows(41, 7, true, 2200), "cancel removes exception immediately");
        expect(!p.clear(), "repeated cancellation is harmless");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(!p.confirm(false, 41, 2100), "failed foreground API cannot create exception");
        expect(!p.allows(41, 7, true, 2200), "failed API restores target");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(!p.confirm(true, 99, 2100), "wrong actual foreground cannot confirm");
        expect(!p.allows(41, 7, true, 2200), "wrong actual foreground restores target");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(!p.confirm(true, 41, 12000), "late confirmation rejected");
    }
    {
        PendingHandoff p;
        confirm(p);
        expect(p.observe(41, 300, 2200), "one expected raw foreground event accepted");
        expect(!p.observe(41, 301, 2300), "second target event is external and cancels");
    }
    {
        PendingHandoff p;
        confirm(p);
        expect(!p.observe(99, 301, 2200), "other raw foreground event cancels");
    }
    {
        PendingHandoff p;
        confirm(p);
        expect(!p.observe(41, 299, 2200), "raw event older than registration rejected");
    }
    {
        PendingHandoff p;
        confirm(p);
        expect(!p.observe(41, 300, 12000), "raw event at deadline rejected");
    }
    {
        PendingHandoff p;
        auto e = entry();
        e.processCreateTime = 0;
        expect(!p.begin(e, 7, 2000, 10000, 300), "incomplete identity rejected");
        expect(!p.begin(entry(), 0, 2000, 10000, 300), "zero transaction rejected");
        expect(!p.begin(entry(), 7, 2000, 0, 300), "invalid clock frequency rejected");
        expect(!p.begin(entry(), 7, std::numeric_limits<int64_t>::max(), 10000, 300),
            "deadline arithmetic overflow rejected");
    }
    {
        PendingHandoff p;
        expect(p.begin(entry(), 8, 2000, 10000, 0xfffffff0u), "register across raw tick wrap");
        expect(p.confirm(true, 41, 2100), "confirm across raw tick wrap");
        expect(p.observe(41, 3, 2200), "raw event tick wrap remains ordered");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(!p.confirm(false, 0, 2100), "zero return from SetForegroundWindow rejects immediately");
        expect(!p.confirmed(), "zero return leaves handoff unconfirmed");
        expect(!p.allows(41, 7, true, 2150), "zero return does not defer restoration");
        expect(!p.observe(41, 300, 2160), "zero return rejects later foreground event");
        const auto original = p.clear();
        expect(original && original->pid == 42 && original->processCreateTime == 44,
            "zero return keeps original identity for immediate recovery");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(p.confirm(true, 0, 2100), "pending 0x0 foreground enters awaiting-confirm stage");
        expect(!p.confirmed(), "0x0 foreground is not confirmed yet");
        expect(!p.allows(99, 7, true, 2150), "other foreground is not deferred while awaiting");
        expect(p.allows(41, 7, true, 2150), "matching target deferred while awaiting confirmation");
        expect(p.observe(41, 300, 2200), "matching raw foreground event confirms pending handoff");
        expect(p.confirmed(), "raw target event transitions awaiting handoff to confirmed");
        expect(p.allows(41, 7, true, 11999), "confirmed handoff remains deferred until deadline");
        expect(!p.observe(41, 301, 2300), "second target event after event-confirm cancels");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(p.confirm(true, 0, 2100), "pending 0x0 enters awaiting-confirm for poll path");
        expect(!p.confirmed(), "poll path stays unconfirmed on initial 0x0");
        expect(p.confirm(true, 0, 2150), "repeated 0x0 poll keeps awaiting-confirm");
        expect(!p.confirmed(), "repeated 0x0 poll does not confirm early");
        expect(p.confirm(true, 41, 2200), "poll seeing target foreground completes confirmation");
        expect(p.confirmed(), "poll completion sets confirmed");
        expect(p.observe(41, 300, 2250), "poll-confirmed handoff still accepts its target foreground event");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(p.confirm(true, 0, 2100), "awaiting before unrelated raw event");
        expect(!p.observe(99, 300, 2200), "unrelated raw foreground event cancels awaiting handoff");
        expect(!p.confirmed(), "unrelated event leaves handoff unconfirmed");
        const auto original = p.clear();
        expect(original && original->hwnd == 41, "unrelated event cancel yields target for recovery");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(p.confirm(true, 0, 2100), "awaiting before unrelated poll foreground");
        expect(!p.confirm(true, 99, 2200), "poll seeing another window rejects awaiting handoff");
        expect(!p.confirmed(), "another window poll rejects confirmation");
        expect(!p.allows(41, 7, true, 2250), "rejected awaiting handoff stops deferring target");
        const auto original = p.clear();
        expect(original && original->hwnd == 41, "another window poll yields target for recovery");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(p.confirm(true, 0, 2100), "awaiting until deadline");
        expect(p.allows(41, 7, true, 11999), "awaiting target allowed just before deadline");
        expect(!p.allows(41, 7, true, 12000), "awaiting target restores at deadline");
        expect(p.expired(12000), "awaiting handoff reports expired at deadline");
        expect(!p.observe(41, 300, 12000), "raw target event at deadline rejected");
        expect(!p.confirm(true, 41, 12000), "poll confirmation at deadline rejected");
        expect(!p.confirmed(), "expired awaiting handoff never confirms");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(p.confirm(true, 88, 2100, 88), "unchanged fgBefore foreground enters awaiting-confirm");
        expect(p.awaitingConfirm() && !p.confirmed(), "fgBefore wait stays unconfirmed");
        expect(p.confirm(true, 88, 2150), "poll still seeing fgBefore remains awaiting-confirm");
        expect(!p.confirm(true, 99, 2200), "poll switching from fgBefore to third window rejects");
        expect(!p.awaitingConfirm() && !p.confirmed() && !p.allows(41, 7, true, 2210),
            "third window stops awaiting deferral immediately");
    }
    {
        PendingHandoff p;
        begin(p);
        expect(p.confirm(true, 88, 2100, 88), "fgBefore wait before target confirmation");
        expect(p.confirm(true, 41, 2200), "poll switching from fgBefore to target confirms");
        expect(!p.awaitingConfirm() && p.confirmed(), "target poll exits awaiting into confirmed");
    }
    std::printf("phase4 pending unit tests PASS=%d FAIL=%d\n", passed, failed);
    return failed ? 1 : 0;
}
