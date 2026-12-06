#include "journal.hpp"
#include <algorithm>
#include <utility>

namespace mg {
namespace {
using Bytes = std::vector<uint8_t>;
constexpr uint32_t magic = 0x314a474d; // MGJ1, explicitly little endian
constexpr size_t headerSize = 8, trailerSize = 4;

class Writer {
public:
    Bytes b;
    void u(uint64_t n, unsigned bytes) {
        for (unsigned i = 0; i < bytes; ++i) b.push_back(uint8_t(n >> (8*i)));
    }
    void time(Ms n) { u(uint64_t(n), 8); } // -1 is the only negative persisted value
    void text(std::string_view s) {
        u(s.size(), 1);
        if (!s.empty()) b.insert(b.end(), s.begin(), s.end());
    }
    void add(const Bytes& other) { b.insert(b.end(), other.begin(), other.end()); }
};
class Reader {
public:
    Reader(const uint8_t* data, size_t n) : p(data), end(data+n) {}
    const uint8_t* p;
    const uint8_t* end;
    bool okay = true;
    size_t left() const { return size_t(end-p); }
    uint64_t u(unsigned bytes) {
        if (bytes > left()) { okay = false; return 0; }
        uint64_t n = 0;
        for (unsigned i = 0; i < bytes; ++i) n |= uint64_t(*p++) << (8*i);
        return n;
    }
    Ms time() {
        const auto n = u(8);
        if (n == UINT64_MAX) return none;
        if (n > uint64_t(maxUtc)) { okay = false; return none; }
        return Ms(n);
    }
    template<class T> T en(T last) {
        const auto x = u(1);
        if (x > uint64_t(last)) { okay = false; return T{}; }
        return T(x);
    }
    bool boolean() {
        const auto val = u(1);
        if (val > 1) okay = false;
        return val == 1;
    }
    template<size_t N> void text(Text<N>& out) {
        const auto n = u(1);
        if (n > left() || !out.set({reinterpret_cast<const char*>(p), size_t(n)}) ||
            (!out.empty() && !visible(out.view()))) { okay = false; return; }
        p += n;
    }
};
uint32_t checksum(const uint8_t* data, size_t n) {
    uint32_t c = ~uint32_t{0};
    for (size_t i = 0; i < n; ++i) {
        c ^= data[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ ((c & 1) ? 0xedb88320U : 0);
    }
    return ~c;
}
uint32_t word(const uint8_t* data) { Reader r(data,4); return uint32_t(r.u(4)); }
std::string stopProof(const BootId& boot,const Id& request) {
    std::string key;
    key.reserve(boot.size()+1+request.size());
    key.append(boot.view());key.push_back('\0');key.append(request.view());
    return key; // exact boot + request identity, no hash collision on CLOSE decisions
}
Bytes encodeEvent(const Event&);
bool decodeEvent(const uint8_t*, size_t, Event&, bool deferred = false);

void writeConfig(Writer& w, const Config& c) {
    w.text(c.ref.view());
    w.u(c.policy.manual,4); w.u(c.policy.session,4); w.u(c.policy.window,4); w.u(c.policy.cumulative,4);
    const auto& s = c.schedule;
    w.u(s.enabled,1); w.u(s.duration,4); w.time(s.from); w.time(s.until);
    w.u(uint8_t(s.type),1); w.u(s.localMinute,2); w.u(s.weekdays,1);
    w.time(s.at); w.u(s.intervalMinutes,4);
}
void readConfig(Reader& r, Config& c) {
    r.text(c.ref);
    c.policy.manual=int32_t(r.u(4)); c.policy.session=int32_t(r.u(4));
    c.policy.window=int32_t(r.u(4)); c.policy.cumulative=int32_t(r.u(4));
    auto& s = c.schedule;
    s.enabled=r.boolean(); s.duration=int32_t(r.u(4)); s.from=r.time(); s.until=r.time();
    s.type=r.en(Recurrence::interval); s.localMinute=uint16_t(r.u(2)); s.weekdays=uint8_t(r.u(1));
    s.at=r.time(); s.intervalMinutes=uint32_t(r.u(4));
}
void writeIntent(Writer& w, const Intent& i) {
    w.text(i.request.view()); w.text(i.config.view()); w.text(i.boot.view()); w.u(i.epoch,4);
    w.time(i.confirmed); w.time(i.expires); w.u(i.duration,4); w.u(i.target,1);
}
void readIntent(Reader& r, Intent& i) {
    r.text(i.request); r.text(i.config); r.text(i.boot); i.epoch=uint32_t(r.u(4));
    i.confirmed=r.time(); i.expires=r.time(); i.duration=int32_t(r.u(4)); i.target=r.boolean();
}
Bytes encodeState(const Ledger& d) {
    Writer w;
    w.u(1,1);
    w.u(d.sequence,8); w.time(d.scheduleFloor); w.time(d.accountingFloor); w.u(d.unknown,1);
    writeConfig(w, d.applied);
    const auto& s=d.session;
    w.u(uint8_t(s.phase),1); w.text(s.id.view()); w.text(s.request.view()); w.text(s.config.view());
    w.u(uint8_t(s.source),1); w.u(s.duration,4); w.time(s.occurrence); w.time(s.started); w.time(s.accountedAt);
    w.u(d.pending.receivedSequence,8);
    writeIntent(w,d.pending.intent);
    w.u(d.history.size(),2);
    for (const auto& i : d.history) { w.time(i.start); w.time(i.end); }
    w.u(d.configRefs.size(),2);
    for (auto h : d.configRefs) w.u(h,8);
    if (!d.deferredStops.empty()) {
        w.u(0x53,1); w.u(d.deferredStops.size(),1);
        for (const auto& e : d.deferredStops) {
            const auto data=encodeEvent(e);
            w.u(data.size(),2); w.add(data);
        }
    }
    if(d.recoveryCause!=RecoveryCause::unspecified||d.recoveryDebt>0) {
        w.u(0x52,1);w.u(1,1);w.u(uint8_t(d.recoveryCause),1);
        w.time(d.recoveryDebt);w.time(d.recoveryDebtAt);
    }
    if (d.applied.scheduleControls || d.reservationCeiling) {
        w.u(0x54,1); w.u(d.reservationCeiling ? 2 : 1,1);
        if (d.reservationCeiling) w.u(d.applied.scheduleControls,1);
        w.u(d.applied.blocks.size(),1);
        for (const auto& b:d.applied.blocks) {
            w.u(b.id,4); w.u(uint8_t(b.kind),1);
            if (b.kind==BlockKind::once) { w.time(b.start); w.time(b.end); }
            else { w.u(b.localMinute,2); w.u(b.durationMinutes,2); w.u(b.weekdays,1); }
        }
        if (d.reservationCeiling) {
            w.u(d.applied.reservations.size(),1);
            for (const auto& r:d.applied.reservations) { w.u(r.id,4); w.time(r.at); w.u(r.duration,4); }
            w.u(d.reservationCeiling,4); w.u(d.reservationDecided,2); w.u(s.reservationId,4);
        }
    }
    return std::move(w.b);
}
bool decodeState(const uint8_t* data, size_t bytes, Ledger& d) {
    Reader r(data,bytes);
    if (r.u(1)!=1) return false;
    d.sequence=r.u(8); d.scheduleFloor=r.time(); d.accountingFloor=r.time(); d.unknown=r.boolean();
    readConfig(r,d.applied);
    d.applied.scheduleControls=false;
    d.applied.blocks.clear();
    d.applied.reservations.clear();
    d.reservationCeiling=0; d.reservationDecided=0;
    auto& s = d.session;
    s.phase=r.en(Session::Phase::unresolved); r.text(s.id); r.text(s.request); r.text(s.config);
    s.source=r.en(Source::reservation); s.duration=int32_t(r.u(4)); s.occurrence=r.time();
    s.reservationId=0;
    s.started=r.time(); s.accountedAt=r.time();
    if (s.phase != Session::Phase::idle && (s.id.empty() || s.request.empty() || s.config.empty() ||
        s.source == Source::none || !durationValid(s.duration) || s.duration > windowSeconds ||
        s.accountedAt < 0 || d.accountingFloor < s.accountedAt ||
        (s.phase == Session::Phase::running && s.started < 0) ||
        (s.phase == Session::Phase::unresolved && !d.unknown))) return false;
    d.pending.receivedSequence=r.u(8);
    readIntent(r,d.pending.intent);
    const auto& i=d.pending.intent;
    if (d.pending.receivedSequence && (d.pending.receivedSequence > d.sequence || i.request.empty() ||
        i.config.empty() || i.boot.empty() || i.confirmed < 0 ||
        i.expires-i.confirmed != ttlSeconds*second || !i.target || !durationValid(i.duration))) return false;
    const size_t intervals = r.u(2);
    if (!r.okay || intervals > intervalMax) return false;
    d.history.clear(); d.history.reserve(intervals);
    for (size_t n = 0; n < intervals; ++n) {
        const Range x{r.time(),r.time()};
        if (x.start < 0 || x.end <= x.start || x.end > d.accountingFloor ||
            (n && x.start < d.history.back().end)) return false;
        d.history.push_back(x);
    }
    if ((s.phase == Session::Phase::running || s.phase == Session::Phase::armed) &&
        (!d.history.empty() && d.history.back().end > s.accountedAt)) return false;
    const size_t refs = r.u(2);
    if (!r.okay || refs > configHistoryMax) return false;
    d.configRefs.clear(); d.configRefs.reserve(refs);
    for (size_t n=0; n<refs; ++n) d.configRefs.push_back(r.u(8));
    if ((!d.applied.ref.empty() && (d.configRefs.empty() || d.configRefs.back() != idFingerprint(d.applied.ref.view()))) ||
        (d.scheduleFloor != none && d.scheduleFloor % minute)) return false;
    d.deferredStops.clear();
    if (r.left()&&*r.p==0x53) {
        r.u(1);
        const auto count=r.u(1);
        if (!count || count>deferredStopMax) return false;
        for (size_t n=0;n<count;++n) {
            const size_t len=r.u(2);
            Event e;
            if (len>r.left() || !decodeEvent(r.p,len,e,true) || e.sequence || e.kind!=Kind::stop_processed ||
                e.source!=Source::remote || e.request.empty() || !e.session.empty() ||
                (e.outcome!=Outcome::close_requested && e.outcome!=Outcome::already_off &&
                 e.outcome!=Outcome::unconfirmed)) return false;
            for (const auto& old : d.deferredStops)
                if (old.boot==e.boot && old.request==e.request) return false;
            d.deferredStops.push_back(e);
            r.p+=len;
        }
    }
    d.recoveryCause=RecoveryCause::unspecified;d.recoveryDebt=0;d.recoveryDebtAt=none;
    if(r.left()&&*r.p==0x52) {
        r.u(1);
        if(r.u(1)!=1)return false;
        d.recoveryCause=r.en(RecoveryCause::other);
        d.recoveryDebt=r.time();d.recoveryDebtAt=r.time();
        if(d.recoveryDebt<0||d.recoveryDebt>windowSeconds*second||
           ((d.recoveryDebt==0)!=(d.recoveryDebtAt==none))||d.recoveryDebtAt>d.accountingFloor)return false;
        if((d.recoveryCause==RecoveryCause::reboot_running||d.recoveryCause==RecoveryCause::reboot_armed)&&
           (!d.unknown||s.phase!=Session::Phase::unresolved))return false;
    }
    if (r.left() && *r.p==0x54) {
        r.u(1);
        const auto version=r.u(1);
        if ((version!=1 && version!=2) || d.applied.ref.empty()) return false;
        d.applied.scheduleControls=version==1 || r.boolean();
        const auto count=r.u(1);
        if (!r.okay || count>blockMax) return false;
        d.applied.blocks.reserve(count);
        for (size_t n=0;n<count;++n) {
            Block b;
            b.id=uint32_t(r.u(4)); b.kind=r.en(BlockKind::weekly);
            if (b.kind==BlockKind::once) { b.start=r.time(); b.end=r.time(); }
            else { b.localMinute=uint16_t(r.u(2)); b.durationMinutes=uint16_t(r.u(2)); b.weekdays=uint8_t(r.u(1)); }
            d.applied.blocks.push_back(b);
        }
        if (version==2) {
            const auto reservations=r.u(1);
            if (!r.okay || reservations>reservationMax) return false;
            d.applied.reservations.reserve(reservations);
            for (size_t n=0;n<reservations;++n) {
                const auto id=uint32_t(r.u(4)); const auto at=r.time(); const auto duration=int32_t(r.u(4));
                d.applied.reservations.push_back({id,at,duration});
            }
            d.reservationCeiling=uint32_t(r.u(4));
            d.reservationDecided=uint16_t(r.u(2));
            s.reservationId=uint32_t(r.u(4));
            if (!d.reservationCeiling || d.reservationDecided>>reservations || s.reservationId>d.reservationCeiling)
                return false;
            for (size_t n=0;n<reservations;++n) {
                const auto& entry=d.applied.reservations[n];
                if (entry.id>d.reservationCeiling ||
                    ((d.reservationDecided&reservationBit(n)) && entry.at>d.scheduleFloor)) return false;
            }
        }
    }
    return r.okay && !r.left() && (d.applied.ref.empty() || valid(d.applied)) &&
        (s.source==Source::reservation)==bool(s.reservationId) &&
        (!s.reservationId || (s.phase!=Session::Phase::idle && s.occurrence>=0 && s.occurrence%minute==0 &&
                              s.occurrence<=d.scheduleFloor));
}
Bytes encodeEvent(const Event& e) {
    Writer w;
    w.text(e.boot.view()); w.u(e.sequence,8); w.u(uint8_t(e.kind),1); w.time(e.occurred);
    w.u(uint8_t(e.quality),1); w.text(e.config.view()); w.text(e.request.view()); w.text(e.session.view());
    w.u(uint8_t(e.source),1); w.u(uint8_t(e.reason),1); w.u(uint8_t(e.outcome),1);
    w.time(e.started); w.time(e.ended); w.time(e.occurrence); w.u(e.plannedSeconds,4); w.time(e.outputMs);
    if (requiresSchedule(e)) {
        w.u(0x54,1); w.u(e.blockId,4); w.u(e.scheduleConfig,1);
        if (e.reservationId) w.u(e.reservationId,4);
    }
    return std::move(w.b);
}
bool decodeEvent(const uint8_t* data, size_t bytes, Event& e, bool deferred) {
    Reader r(data,bytes);
    r.text(e.boot); e.sequence=r.u(8); e.kind=r.en(Kind::occurrence_decided); e.occurred=r.time();
    e.quality=r.en(Quality::holdover); r.text(e.config); r.text(e.request); r.text(e.session);
    e.source=r.en(Source::reservation); e.reason=r.en(Reason::recurring_priority); e.outcome=r.en(Outcome::rejected);
    e.started=r.time(); e.ended=r.time(); e.occurrence=r.time(); e.plannedSeconds=int32_t(r.u(4)); e.outputMs=r.time();
    if (r.left()) {
        if (r.u(1)!=0x54) return false;
        e.blockId=uint32_t(r.u(4)); e.scheduleConfig=r.boolean();
        if (r.left()) { e.reservationId=uint32_t(r.u(4)); if (!e.reservationId) return false; }
        if (!requiresSchedule(e) || deferred || e.config.empty() ||
            (e.scheduleConfig && e.kind!=Kind::config_applied)) return false;
    }
    return r.okay && !r.left() && (e.reason==Reason::block_window_active)==bool(e.blockId) &&
        (e.source==Source::reservation)==bool(e.reservationId) &&
        (!e.reservationId || (e.occurrence>=0 && e.occurrence%minute==0 &&
         (e.kind==Kind::session_started || e.kind==Kind::session_ended ||
          e.kind==Kind::recovered || e.kind==Kind::occurrence_decided))) &&
        (e.sequence || deferred) && e.sequence <= uint64_t(INT64_MAX) &&
        !e.boot.empty() && ((e.occurred == none) == (e.quality == Quality::unknown));
}
Bytes frame(const Bytes& state, const std::vector<Bytes>& reports, const std::vector<uint64_t>& acks) {
    Writer w;
    w.u(magic,4); w.u(0,4);
    w.u(state.size(),2); w.u(reports.size(),1); w.u(acks.size(),1); w.add(state);
    for (const auto& p : reports) { w.u(p.size(),2); w.add(p); }
    for (auto seq : acks) w.u(seq,8);
    const auto length = uint32_t(w.b.size() + trailerSize);
    for (unsigned i=0; i<4; ++i) w.b[4+i]=uint8_t(length>>(8*i));
    w.u(checksum(w.b.data(),w.b.size()),4);
    return std::move(w.b);
}
bool ackSequence(const EventId& id, uint64_t& seq) {
    const auto v=id.view();
    const auto at=v.rfind('.');
    if (at==v.npos || at+1==v.size()) return false;
    seq=0;
    for (size_t i=at+1;i<v.size();++i) {
        const char c=v[i];
        if (c<'0' || c>'9' || seq > (uint64_t(INT64_MAX)-unsigned(c-'0'))/10) return false;
        seq=seq*10+unsigned(c-'0');
    }
    return seq != 0;
}
}

std::vector<uint8_t> Journal::genesis() { return frame(encodeState(Ledger{}),{},{}); }
bool Journal::readFrame(uint32_t at, Bytes& b) {
    uint8_t head[headerSize];
    if (at > used_ || used_-at < headerSize || !file_.read(at,head,sizeof head) || word(head)!=magic)
        return false;
    const uint32_t n=word(head+4);
    if (n > maxFrame || n < headerSize+4+trailerSize || n > used_-at) return false;
    b.resize(n);
    if (!file_.read(at,b.data(),n) || word(b.data())!=magic || word(b.data()+4)!=n) return false;
    return word(b.data()+n-trailerSize)==checksum(b.data(),n-trailerSize);
}

bool Journal::indexFrame(const Bytes& b, uint32_t at, Ledger* restored) {
    Reader r(b.data()+headerSize,b.size()-headerSize-trailerSize);
    const size_t stateLen=r.u(2), events=r.u(1), acks=r.u(1);
    if (!r.okay || stateLen > r.left() || events > batchMax || acks > batchMax || (!at && !stateLen))
        return false;
    if (stateLen) {
        if (restored) {
            if (!decodeState(r.p,stateLen,*restored) || restored->sequence<sequence_ ||
                restored->sequence>uint64_t(INT64_MAX)) return false;
            sequence_=restored->sequence;
        }
        stateBytes_.assign(r.p,r.p+stateLen);
        r.p+=stateLen;
    }
    for (size_t n=0; n<events; ++n) {
        const size_t len=r.u(2);
        Event e;
        if (!len || len>r.left() || !decodeEvent(r.p,len,e) || e.sequence>sequence_ ||
            (!index_.empty() && e.sequence<=index_.back().sequence) || index_.size()>=backlogMax)
            return false;
        index_.push_back({e.sequence,at+uint32_t(r.p-b.data()),checksum(r.p,len),uint16_t(len),requiresSchedule(e)});
        // A stale-target audit has the processing boot, not the target boot.
        // It is never proof that a real STOP for this boot already ran.
        if(e.kind==Kind::stop_processed && e.source==Source::remote && e.reason!=Reason::stale_boot)
            stops_.push_back({e.sequence,stopProof(e.boot,e.request)});
        r.p+=len;
    }
    for (size_t n=0; n<acks; ++n) {
        const auto seq=r.u(8);
        auto i=std::lower_bound(index_.begin(),index_.end(),seq,[](const Index& x,uint64_t s){return x.sequence<s;});
        if (i==index_.end() || i->sequence!=seq) return false;
        index_.erase(i);
        stops_.erase(std::remove_if(stops_.begin(),stops_.end(),[&](const Receipt& s){return s.sequence==seq;}),stops_.end());
    }
    if (!r.okay || r.left()) return false;
    lastFrame_=at;
    lastCrc_=word(b.data()+b.size()-trailerSize);
    return true;
}

bool Journal::restore(Ledger& out) {
    okay_=false;inferredReboot_=false; used_=0; sequence_=0; index_.clear(); stops_.clear(); stateBytes_.clear();
    const auto n=file_.size();
    if (n<=0 || n>maxLog) return false;
    used_=uint32_t(n);
    index_.reserve(backlogMax);
    Bytes b;
    Ledger read;
    for (uint32_t at=0; at<used_;) {
        if (!readFrame(at,b) || !indexFrame(b,at,&read)) { index_.clear();stops_.clear();return false; }
        at+=uint32_t(b.size());
    }
    if(read.unknown&&read.session.phase==Session::Phase::unresolved&&
       read.recoveryCause==RecoveryCause::unspecified&&legacyRebootProof(read)) {
        read.recoveryCause=RecoveryCause::reboot_running;
        inferredReboot_=true; // Controller must persist this inference before STOP settlement.
    }
    out=std::move(read);
    return okay_=true;
}

bool Journal::legacyRebootProof(const Ledger& target) {
    // Only a complete validated running->reboot-terminal transition proves
    // legacy provenance. ACK alone may retain it; compaction may erase it.
    auto same=[&](const Session& s) {
        const auto& t=target.session;
        return s.id==t.id&&s.request==t.request&&s.config==t.config&&s.source==t.source&&
            s.duration==t.duration&&s.started==t.started&&s.occurrence==t.occurrence&&s.accountedAt==t.accountedAt&&
            s.reservationId==t.reservationId;
    };
    Bytes b;Ledger previous;
    bool have=false,eligible=false,knownRunning=false;
    BootId startBoot;
    for(uint32_t at=0;at<used_;) {
        if(!readFrame(at,b))return false;
        Reader r(b.data()+headerSize,b.size()-headerSize-trailerSize);
        const auto len=r.u(2),count=r.u(1);r.u(1);
        Ledger current=previous;
        bool transition=false;
        if(len) {
            if(len>r.left()||!decodeState(r.p,len,current))return false;
            transition=have&&!previous.unknown&&previous.session.phase==Session::Phase::running&&
                same(previous.session)&&current.unknown&&current.session.phase==Session::Phase::unresolved&&same(current.session);
            if(eligible&&(!current.unknown||current.session.phase!=Session::Phase::unresolved||
                          !same(current.session)||current.recoveryCause!=RecoveryCause::unspecified))eligible=false;
            r.p+=len;have=true;
        }
        bool proof=false,adverse=false;
        for(size_t n=0;n<count;++n) {
            const auto bytes=r.u(2);Event e;
            if(bytes>r.left()||!decodeEvent(r.p,bytes,e))return false;
            r.p+=bytes;
            const auto& s=target.session;
            const bool identity=e.session==s.id&&e.request==s.request&&e.config==s.config&&e.source==s.source;
            if(identity&&e.kind==Kind::session_started&&e.started==s.started&&e.plannedSeconds==s.duration&&
               current.session.phase==Session::Phase::running&&!current.unknown&&same(current.session)) {
                knownRunning=true;startBoot=e.boot;
            }
            const bool terminal=identity&&e.kind==Kind::session_ended&&e.reason==Reason::reboot_interrupted&&
                e.outcome==Outcome::unknown&&e.outputMs==none&&e.ended==none&&e.started==s.started&&
                e.plannedSeconds==s.duration&&e.occurrence==s.occurrence;
            if(terminal&&transition&&knownRunning&&!startBoot.empty()&&e.boot!=startBoot)proof=true;
            if(e.kind==Kind::fault||(e.kind==Kind::session_ended&&e.outcome==Outcome::unknown&&!terminal))
                adverse=true;
        }
        if(transition)eligible=proof&&!adverse;
        else if(eligible&&adverse)eligible=false;
        previous=std::move(current);at+=uint32_t(b.size());
    }
    return eligible&&same(previous.session)&&previous.unknown;
}

bool Journal::verifyTail() {
    if (!okay_) return false;
    Bytes b;
    return okay_=(file_.size()==used_ && readFrame(lastFrame_,b) && word(b.data()+b.size()-trailerSize)==lastCrc_ &&
                  lastFrame_+b.size()==used_);
}

bool Journal::readEvent(const Index& i, Event& e) {
    Bytes b(i.length);
    return file_.read(i.offset,b.data(),b.size()) && checksum(b.data(),b.size())==i.crc &&
        decodeEvent(b.data(),b.size(),e) && e.sequence==i.sequence;
}

std::vector<Event> Journal::pending(uint64_t priority,bool includeSchedule) {
    std::vector<Event> out;
    if (!okay_) return out;
    out.reserve(std::min(batchMax,index_.size()));
    auto add=[&](const Index& i) {
        Event e;
        if (!readEvent(i,e)) { okay_=false; out.clear(); return false; }
        out.push_back(e);
        return true;
    };
    // With a legacy server, leave extended events pending under their
    // original IDs while ordinary reports and STOP receipts can still pass.
    const Index* urgent=nullptr;
    for (const auto& i:index_) {
        if (i.schedule && !includeSchedule) continue;
        if (out.size()<batchMax) {
            if (!add(i)) return out;
        } else if (i.sequence==priority) {
            urgent=&i;
            break;
        } else if (!priority || i.sequence>priority) break;
    }
    if (urgent) {
        out.pop_back();
        add(*urgent);
    }
    return out;
}
bool Journal::hasStopReceipt(const BootId& boot, const Id& request) {
    if (!okay_) return false;
    const auto b=boot.view(),r=request.view();
    for (const auto& i : stops_) {
        const std::string_view k=i.key;
        if(k.size()==b.size()+1+r.size()&&k[b.size()]=='\0'&&
           k.substr(0,b.size())==b&&k.substr(b.size()+1)==r)return true;
    }
    return false;
}

bool Journal::commit(const Ledger* state, const std::vector<Event>& add, const std::vector<EventId>& ack) {
    if (!okay_ || add.size()>batchMax || ack.size()>batchMax || index_.size()+add.size()>backlogMax) return false;
    const uint64_t next=state ? state->sequence : sequence_;
    if (next>uint64_t(INT64_MAX) || next!=sequence_+add.size()) return okay_=false;
    std::vector<Bytes> blobs;
    for (const auto& e : add) {
        if (e.sequence!=sequence_+blobs.size()+1) return okay_=false;
        blobs.emplace_back(encodeEvent(e));
    }
    std::vector<uint64_t> acks;
    for (const auto& id : ack) {
        uint64_t seq;
        if (!ackSequence(id,seq) || std::find(acks.begin(),acks.end(),seq)!=acks.end()) continue;
        auto i=std::lower_bound(index_.begin(),index_.end(),seq,[](const Index& x,uint64_t s){return x.sequence<s;});
        if (i==index_.end() || i->sequence!=seq) continue;
        Event e;
        if (!readEvent(*i,e)) return okay_=false;
        if (eventId(e)==id) acks.push_back(seq);
    }
    if (!state && blobs.empty() && acks.empty()) return true;
    auto data=frame(state ? encodeState(*state) : Bytes{},blobs,acks);
    if (data.size()>maxFrame || data.size()>maxLog-used_ || !file_.append(data.data(),data.size())) return okay_=false;
    sequence_=next;
    if (!indexFrame(data,used_)) return okay_=false;
    used_+=uint32_t(data.size());
    return true;
}

bool Journal::prepare(size_t frames) {
    if (!okay_ || frames>maxLog/maxFrame) return false;
    if (maxLog-used_>=frames*maxFrame) return true;
    return compact() && maxLog-used_>=frames*maxFrame;
}

bool Journal::compact() {
    if (!file_.beginReplacement()) return okay_=false;
    Bytes data=frame(stateBytes_,{},{});
    bool wrote=file_.writeReplacement(data.data(),data.size());
    uint32_t bytes=uint32_t(data.size());
    for (size_t i=0; wrote && i<index_.size();) {
        std::vector<Bytes> group;
        for (size_t j=0; j<4 && i<index_.size(); ++j,++i) {
            Event e;
            if (!readEvent(index_[i],e)) { wrote=false; break; }
            group.push_back(encodeEvent(e));
        }
        if (!wrote) break;
        data=frame({},group,{});
        bytes+=uint32_t(data.size());
        wrote=bytes<=maxLog && file_.writeReplacement(data.data(),data.size());
    }
    if (!wrote || !file_.publishReplacement()) {
        file_.discardReplacement();
        return okay_=false;
    }
    Ledger d;
    return restore(d); // crc/length/indices verified after rename before next admission
}
}
