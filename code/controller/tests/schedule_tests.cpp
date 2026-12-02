#include "fixture.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace mg;
using namespace mg::test;

namespace {
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x " (line " + std::to_string(__LINE__) + ")"); } while (false)

Block once(uint32_t id,Ms start,Ms end) { return {id,BlockKind::once,start,end}; }

const Event& decision(const std::vector<Event>& reports,uint32_t reservationId) {
    const auto i=std::find_if(reports.begin(),reports.end(),[&](const Event& e) {
        return e.kind==Kind::occurrence_decided && e.reservationId==reservationId;
    });
    CHECK(i!=reports.end());
    return *i;
}
size_t decisions(const std::vector<Event>& reports,uint32_t id) {
    return std::count_if(reports.begin(),reports.end(),[&](const Event& e) {
        return e.kind==Kind::occurrence_decided && e.reservationId==id;
    });
}

void calendarEdges() {
    Config c;
    c.ref=id("calendar"); c.scheduleControls=true;
    Ms sunday;
    CHECK(parseUtc("2026-11-22T15:00:00Z",sunday)); // Sunday 22:00 in Hanoi
    c.blocks={{2,BlockKind::weekly,none,none,22*60,30*60,64},once(3,sunday,sunday+3*day)};
    CHECK(valid(c) && !activeBlock(c,sunday-1));
    CHECK(nextBlockStart(c,sunday-1).id==2 && nextBlockStart(c,sunday-1).wall==sunday);
    CHECK(activeBlock(c,sunday)==2 && activeBlock(c,sunday+3*60*minute)==2);
    CHECK(activeBlock(c,sunday+30*60*minute-1)==2 && activeBlock(c,sunday+30*60*minute)==3);
    CHECK(activeBlock(c,sunday+3*day-1)==3 && !activeBlock(c,sunday+3*day));
    c.blocks={once(4,sunday,sunday+day),once(7,sunday+day,sunday+2*day)};
    CHECK(activeBlock(c,sunday+day-1)==4 && activeBlock(c,sunday+day)==7);
    CHECK(!activeBlock(c,sunday+2*day));
    c.blocks={{1,BlockKind::weekly,none,none,0,10080,1}};
    CHECK(valid(c) && activeBlock(c,sunday-30*day)==1 && activeBlock(c,sunday+30*day)==1);
}

void allSourcesAndStopAtBlock() {
    Fixture f;
    auto c=f.config();
    c.scheduleControls=true;
    c.blocks={once(1,baseTime+minute,baseTime+3*minute)};
    c.schedule.enabled=true; c.schedule.localMinute=7*60+1;
    c.reservations={{5,baseTime+2*minute,15}};
    f.apply(c);
    f.advance(30*second);
    const auto pending=f.intent("offered-before-block",60);
    f.candidate(pending); f.offer();
    f.advance(30*second-10);
    f.clock.elapse(10);
    Exchange reply; reply.grants={{pending,id("grant")}};
    f.c->tick(true,false,&reply,f.sent);
    CHECK(!f.actuator.opens && f.c->snapshot().blocked==Reason::block_window_active);
    CHECK(!f.c->ledger().pending.receivedSequence);
    const auto remote=f.intent("after-boundary");
    f.candidate(remote);
    f.advance(minute);
    const auto reports=f.offer();
    for (auto source:{Source::local_button,Source::remote,Source::schedule,Source::reservation}) {
        CHECK(std::any_of(reports.begin(),reports.end(),[&](const Event& e) {
            return e.source==source && e.config==c.ref && e.blockId==1 && e.reason==Reason::block_window_active;
        }));
    }
    CHECK(decision(reports,5).outcome==Outcome::rejected);
    CHECK(std::any_of(reports.begin(),reports.end(),[&](const Event& e) {
        return e.request==pending.request && e.kind==Kind::request_rejected && e.blockId==1;
    }));
    f.stop("stop-in-block");
    CHECK(find(f.offer(),Kind::stop_processed) && f.c->snapshot().epoch==1);
    f.advance(minute);
    CHECK(!f.actuator.opens && f.c->snapshot().ready);
    f.tick(true);
    CHECK(f.actuator.opens==1);
}

void outputFenceAndUntrustedClock() {
    for (bool slowOpen:{false,true}) {
        Fixture f;
        auto c=f.config();
        c.scheduleControls=true; c.blocks={once(9,baseTime+minute,baseTime+3*minute)};
        f.apply(c);
        f.advance(minute-100);
        if (slowOpen) f.actuator.beforeOpen=[&] { f.clock.elapse(100); };
        f.tick(true);
        if (slowOpen) {
            CHECK(!f.actuator.opens);
            CHECK(find(f.offer(),Kind::request_rejected,Reason::block_window_active));
        } else {
            CHECK(f.actuator.opens==1 && f.actuator.deadline==minute);
            f.clock.elapse(100);
            CHECK(!f.actuator.read().on); // independent of Controller::tick()
            f.tick();
            const auto reports=f.offer();
            const auto* end=find(reports,Kind::session_ended,Reason::block_window_active);
            CHECK(end && end->blockId==9 && end->outputMs==100 && end->outcome==Outcome::stopped);
        }
    }
    Fixture f;
    auto c=f.config();
    c.scheduleControls=true; c.blocks={once(1,baseTime+2*minute,baseTime+3*minute)};
    f.apply(c); f.tick(true); f.advance(second);
    f.clock.s.quality=Quality::unknown;
    f.tick(true);
    const auto reports=f.offer();
    const auto* end=find(reports,Kind::session_ended,Reason::time_unknown);
    CHECK(end && end->outputMs==second && end->ended==none && f.actuator.opens==1 && !f.c->snapshot().on);
}

void correctionAndStopWinAtBoundary() {
    for (bool rawStop:{false,true}) {
        Fixture f;
        auto c=f.config();
        c.scheduleControls=true; c.blocks={once(7,baseTime+minute,baseTime+2*minute)};
        f.apply(c); f.advance(50*second); f.tick(true);
        f.advance(9800);
        if (rawStop) {
            f.clock.elapse(200); f.actuator.pressStop();
        } else {
            f.clock.s.wall+=200; // trusted adjustment hits the civil boundary first
            CHECK(f.actuator.d.on && f.actuator.deadline==minute);
        }
        f.tick(true);
        const auto why=rawStop ? Reason::stopped : Reason::block_window_active;
        const auto records=f.offer();
        const auto* end=find(records,Kind::session_ended,why);
        CHECK(end && end->outcome==Outcome::stopped && end->blockId==(rawStop ? 0U : 7U));
        CHECK(f.actuator.opens==1 && !f.c->snapshot().on);
    }
}

void clockChangesAfterFinalCoreSample() {
    for (const Ms step:{Ms{500},Ms{751},Ms{1000},Ms{60000}}) {
        Fixture f;
        auto c=f.config();
        c.scheduleControls=true;
        c.blocks={once(3,baseTime+minute,baseTime+3*minute)};
        f.apply(c); f.advance(minute-400);
        f.actuator.beforeOpen=[&] { f.clock.s.wall+=step; };
        f.tick(true);
        const auto reports=f.offer();
        const auto* rejected=find(reports,Kind::request_rejected,Reason::block_window_active);
        CHECK(f.actuator.opens==0 && rejected && rejected->blockId==3);
        CHECK(f.c->ledger().session.phase==Session::Phase::idle);
    }
    for (bool stop:{false,true}) {
        Fixture f;
        auto c=f.config();
        c.scheduleControls=true;
        c.blocks={once(5,baseTime+minute,baseTime+3*minute)};
        f.apply(c); f.advance(minute-100);
        f.actuator.beforeOpen=[&] {
            f.clock.s.quality=Quality::unknown;
            if (stop) f.actuator.pressStop();
        };
        f.tick(true);
        const auto reports=f.offer();
        CHECK(f.actuator.opens==0);
        CHECK(find(reports,Kind::request_rejected,stop ? Reason::stopped : Reason::time_unknown));
    }
}

void retreatIntoJustEndedBlock() {
    Fixture f;
    auto c=f.config();
    c.scheduleControls=true;
    c.blocks={once(9,baseTime,baseTime+minute)};
    f.apply(c); f.advance(minute+100);
    f.actuator.beforeOpen=[&] { f.clock.s.wall-=200; };
    f.tick(true);
    const auto reports=f.offer();
    const auto* rejected=find(reports,Kind::request_rejected,Reason::block_window_active);
    CHECK(f.actuator.opens==0 && rejected && rejected->blockId==9);
}

void revisionEditsAndDowngrade() {
    Fixture f;
    auto c=f.config();
    c.scheduleControls=true; c.blocks={once(1,baseTime+10*minute,baseTime+2*day)};
    c.reservations={{10,baseTime+5*minute,15},{8,baseTime+7*minute,30}};
    f.apply(c);
    CHECK(f.c->ledger().reservationCeiling==10);
    auto edit=c;
    edit.ref=id("edit"); edit.reservations={{8,baseTime+4*minute,45},{11,baseTime+8*minute,15}};
    f.apply(edit); f.reboot(false);
    CHECK(f.c->ledger().applied==edit && f.c->ledger().reservationCeiling==11);
    f.apply(f.config("legacy"));
    CHECK(find(f.offer(),Kind::config_rejected,Reason::schedule_downgrade));
    auto reused=edit; reused.ref=id("reuse");
    reused.reservations={{10,baseTime+4*minute,15}};
    f.apply(reused);
    CHECK(f.c->ledger().applied==edit && find(f.offer(),Kind::config_rejected,Reason::invalid_config));
    f.apply(c); // stale revision with valid entries
    CHECK(find(f.offer(),Kind::config_rejected,Reason::stale_config));
    auto empty=edit; empty.ref=id("empty"); empty.blocks.clear(); empty.reservations.clear();
    f.clock.s.quality=Quality::unknown;
    f.apply(empty);
    CHECK(f.c->ledger().applied==edit && find(f.offer(),Kind::config_rejected,Reason::time_unknown));
    f.clock.s.quality=Quality::synced;
    f.apply(empty);
    f.apply(f.config("without-extension")); f.reboot(false);
    CHECK(!f.c->ledger().applied.scheduleControls && f.c->ledger().reservationCeiling==11);
    f.apply(reused);
    CHECK(f.c->ledger().applied.ref==id("without-extension"));
}

void recurringCollisionAndBusy() {
    Fixture f;
    auto c=f.config("timed");
    c.scheduleControls=true;
    c.schedule={true,120,0,none,Recurrence::weekly,7*60+1,4,none,0};
    c.reservations={{1,baseTime+minute,15},{2,baseTime+2*minute,15},{3,baseTime+4*minute,15}};
    f.apply(c); f.advance(4*minute);
    const auto all=f.offer();
    CHECK(f.actuator.opens==2);
    CHECK(decision(all,1).outcome==Outcome::skipped && decision(all,1).reason==Reason::recurring_priority);
    CHECK(decision(all,2).outcome==Outcome::rejected && decision(all,2).reason==Reason::busy);
    const auto& last=decision(all,3);
    CHECK(last.outcome==Outcome::started && !last.request.empty() && !last.session.empty());
    CHECK(f.c->snapshot().active.reservationId==3 && f.c->ledger().reservationDecided==7);
    f.stop();
    auto replay=c; replay.ref=id("replay");
    replay.reservations[2].at=baseTime+5*minute;
    f.apply(replay); f.advance(minute);
    CHECK(f.actuator.opens==2 && f.c->ledger().applied.ref==c.ref);
    auto same=c; same.ref=id("same"); same.policy.manual=60;
    f.apply(same); f.reboot(false); f.advance(minute);
    CHECK(f.actuator.opens==2 && f.c->ledger().reservationDecided==7 && decisions(f.offer(),3)==1);
}

void clockJumpAndLostQuality() {
    for (bool loseClock:{false,true}) {
        Fixture f;
        auto c=f.config();
        c.scheduleControls=true; c.reservations={{1,baseTime+minute,15},{2,baseTime+2*minute,15}};
        f.apply(c);
        f.advance(55*second);
        if (loseClock) { f.clock.s.quality=Quality::unknown; f.tick(); }
        // Monotonic elapsed spans both opportunities while the restored civil
        // reading is still in the minute before both opportunities.
        f.clock.s.mono+=70*second;
        f.clock.s.wall+=second;
        f.clock.s.quality=Quality::synced;
        f.tick();
        const auto records=f.offer();
        const auto why=loseClock ? Reason::missed_boundary : Reason::clock_jump;
        CHECK(decision(records,1).reason==why && decision(records,2).reason==why);
        CHECK(f.c->ledger().reservationDecided==3 && !f.actuator.opens);
        f.reboot(false); f.advance(3*minute);
        CHECK(!f.actuator.opens && decisions(f.offer(),1)==1 && decisions(f.offer(),2)==1);
    }
    Fixture off;
    auto c=off.config(); c.scheduleControls=true; c.reservations={{1,baseTime+minute,15}};
    off.apply(c);
    off.clock.elapse(minute+100);
    off.reboot();
    off.clock.s.quality=Quality::synced; off.tick();
    CHECK(!off.actuator.opens && decision(off.offer(),1).reason==Reason::missed_boundary);
}

void stopWinsTheOccurrence() {
    Fixture f;
    auto c=f.config();
    c.scheduleControls=true; c.reservations={{1,baseTime+minute,15},{2,baseTime+2*minute,15}};
    f.apply(c); f.advance(45*second);
    const auto pending=f.intent();
    f.candidate(pending); f.offer(); f.advance(15*second-1); f.clock.elapse(1);
    Exchange x;
    x.stops={{id("fresh-stop"),f.c->bootId(),f.clock.s.wall,true}};
    x.grants={{pending,id("old-grant")}};
    f.c->tick(true,false,&x,f.sent);
    CHECK(!f.actuator.opens && f.c->snapshot().epoch==1);
    CHECK(decision(f.offer(),1).reason==Reason::remote_stop);
    f.grant(pending); f.advance(minute);
    CHECK(f.actuator.opens==1 && f.c->snapshot().active.reservationId==2 && decisions(f.offer(),1)==1);
}

void armedAndRunningRebootProtectBudget() {
    for (bool armed:{false,true}) {
        Fixture f;
        auto c=f.config("recovery",{15,60,windowSeconds,60});
        c.scheduleControls=true; c.reservations={{1,baseTime+minute,60},{2,baseTime+2*minute,15}};
        f.apply(c);
        std::vector<uint8_t> image;
        f.actuator.beforeOpen=[&] { image=f.storage.live; };
        f.advance(minute);
        CHECK(f.actuator.opens==1 && !image.empty());
        if (armed) f.storage.live=image;
        f.reboot(false);
        CHECK(f.c->ledger().unknown && f.c->snapshot().blocked==Reason::outcome_unknown);
        const auto reboot=f.offer();
        CHECK(decision(reboot,1).outcome==(armed ? Outcome::unknown : Outcome::started));
        const auto* end=find(reboot,Kind::session_ended,Reason::reboot_interrupted);
        CHECK(end && end->reservationId==1 && end->outcome==Outcome::unknown && end->outputMs==none);
        CHECK(bool(find(reboot,Kind::session_started))!=armed);
        f.tick(true);
        CHECK(f.actuator.opens==1);
        f.stop("settle-after-reboot");
        CHECK(!f.c->ledger().unknown && f.c->ledger().recoveryDebt==minute);
        const auto settled=f.offer();
        const auto* evidence=find(settled,Kind::recovered,Reason::reboot_interrupted_recovered);
        CHECK(evidence && evidence->reservationId==1 && evidence->session==end->session);
        f.advance(minute);
        CHECK(f.actuator.opens==1 && decision(f.offer(),2).reason==Reason::rolling_limit);
        CHECK(decisions(f.offer(),1)==1);
    }
}

void boundedBatchSurvivesCompaction() {
    Fixture f;
    auto c=f.config();
    c.scheduleControls=true;
    for (uint32_t i=1;i<=16;++i) c.reservations.push_back({i,baseTime+Ms(i)*minute,15});
    for (uint32_t i=1;i<=16;++i) c.blocks.push_back(once(i,baseTime+day,baseTime+2*day));
    f.apply(c);
    // Force a large persisted v1 ledger alongside the extended queue.
    Ledger d=f.c->ledger();
    d.accountingFloor=baseTime;
    for (size_t i=0;i<intervalMax;++i) d.history.push_back({baseTime-10000+Ms(2*i),baseTime-9999+Ms(2*i)});
    while (d.configRefs.size()<configHistoryMax) d.configRefs.insert(d.configRefs.begin(),d.configRefs.size());
    CHECK(f.journal->commit(&d));
    f.reboot(false);
    f.gap(17*minute);
    CHECK(f.c->ledger().reservationDecided==UINT16_MAX && !f.actuator.opens);
    size_t collected=0;
    for (int batch=0;batch<2;++batch) {
        const auto offered=f.offer();
        collected+=std::count_if(offered.begin(),offered.end(),[](const Event& e) {
            return e.reservationId && e.reason==Reason::clock_jump;
        });
        f.ack();
    }
    CHECK(collected==16);
    CHECK(f.journal->prepare(Journal::maxLog/Journal::maxFrame));
    CHECK(f.storage.replacements>0);
    f.reboot(false);
    CHECK(f.c->ledger().reservationDecided==UINT16_MAX && f.c->ledger().reservationCeiling==16 &&
          f.c->ledger().applied==c && f.c->ledger().history.size()==intervalMax && f.offer().empty());
}

void tornDecisionFailsClosed() {
    Fixture f;
    auto c=f.config();
    c.scheduleControls=true; c.reservations={{1,baseTime+minute,15}};
    f.apply(c); f.advance(minute-10);
    f.storage.partialAt=f.storage.appendNumber+1;
    f.advance(10);
    CHECK(f.actuator.opens==0 && !f.c->snapshot().ready);
    f.reboot(false); f.stop();
    CHECK(f.actuator.opens==0 && f.c->snapshot().blocked==Reason::storage_fault);
}

void fullReportQueueRetiresWithoutReplay() {
    Fixture f;
    auto c=f.config();
    c.scheduleControls=true; c.reservations={{1,baseTime+minute,15}};
    f.apply(c);
    Ledger d=f.c->ledger();
    while (f.journal->queued()<backlogMax) {
        std::vector<Event> reports;
        const auto count=std::min(batchMax,backlogMax-f.journal->queued());
        for (size_t n=0;n<count;++n) {
            Event e;
            e.boot=f.c->bootId(); e.sequence=++d.sequence; e.kind=Kind::config_rejected;
            e.config=c.ref; e.reason=Reason::invalid_config;
            reports.push_back(e);
        }
        CHECK(f.journal->commit(&d,reports));
    }
    f.reboot(false); f.advance(minute);
    CHECK(f.c->ledger().reservationDecided==1 && f.actuator.opens==0 && f.c->evidenceGaps()==1);
    for (size_t n=0;n<backlogMax/batchMax;++n) {
        f.offer();
        f.ack();
    }
    CHECK(f.c->queued()==0);
    f.reboot(false);
    f.clock.s.wall=baseTime; f.tick();
    f.advance(2*minute);
    CHECK(f.c->ledger().reservationDecided==1 && f.actuator.opens==0 && f.offer().empty());
}

void rollbackFixtures(const std::filesystem::path& dir) {
    const auto write=[&](const Fixture& f,const char* name) {
        const auto path=dir/name;
        CHECK(!std::filesystem::exists(path));
        std::ofstream out(path,std::ios::binary);
        const auto& bytes=f.storage.live;
        out.write(reinterpret_cast<const char*>(bytes.data()),std::streamsize(bytes.size()));
        CHECK(out.good());
    };
    Fixture f;
    auto c=f.config("legacy-good");
    f.apply(c); write(f,"legacy-good.bin");
    c.ref=id("block"); c.scheduleControls=true;
    c.blocks={once(1,baseTime+minute,baseTime+2*minute)};
    f.apply(c); write(f,"protected-block.bin");
    c.ref=id("queue"); c.blocks.clear(); c.reservations={{1,baseTime+minute,15}};
    f.apply(c); write(f,"protected-queue.bin");
    c.ref=id("explicit-clear"); c.reservations.clear();
    f.apply(c); f.apply(f.config("back-to-v1"));
    f.offer(); f.ack();
    // Drive normal idle compaction, dropping accumulated acknowledged frames.
    for (int n=0;n<150;++n) CHECK(f.journal->commit(&f.c->ledger()));
    CHECK(f.journal->prepare(Journal::maxLog/Journal::maxFrame));
    CHECK(f.storage.replacements>0 && f.c->ledger().reservationCeiling==1);
    write(f,"protected-id-after-clear.bin");
}
}

int main(int argc,char** argv) {
    if (argc==3 && std::string_view(argv[1])=="--rollback-fixtures") {
        try { rollbackFixtures(argv[2]); return 0; }
        catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
    }
    if (argc!=1) return 2;
    const std::pair<const char*,void(*)()> tests[]={
        {"calendarEdges",calendarEdges},
        {"allSourcesAndStopAtBlock",allSourcesAndStopAtBlock},
        {"outputFenceAndUntrustedClock",outputFenceAndUntrustedClock},
        {"correctionAndStopWinAtBoundary",correctionAndStopWinAtBoundary},
        {"clockChangesAfterFinalCoreSample",clockChangesAfterFinalCoreSample},
        {"retreatIntoJustEndedBlock",retreatIntoJustEndedBlock},
        {"revisionEditsAndDowngrade",revisionEditsAndDowngrade},
        {"recurringCollisionAndBusy",recurringCollisionAndBusy},
        {"clockJumpAndLostQuality",clockJumpAndLostQuality},
        {"stopWinsTheOccurrence",stopWinsTheOccurrence},
        {"armedAndRunningRebootProtectBudget",armedAndRunningRebootProtectBudget},
        {"boundedBatchSurvivesCompaction",boundedBatchSurvivesCompaction},
        {"tornDecisionFailsClosed",tornDecisionFailsClosed},
        {"fullReportQueueRetiresWithoutReplay",fullReportQueueRetiresWithoutReplay},
    };
    unsigned passes=0;
    for (const auto& [name,test]:tests) {
        try { test(); ++passes; std::cout<<"PASS "<<name<<'\n'; }
        catch (const std::exception& e) { std::cout<<"FAIL "<<name<<" "<<e.what()<<'\n'; }
    }
    std::cout<<"TOTAL "<<passes<<" PASS, "<<std::size(tests)-passes<<" FAIL\n";
    return passes==std::size(tests) ? 0 : 1;
}
