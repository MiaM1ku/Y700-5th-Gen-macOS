// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "TorchSpmi.h"
#include <assert.h>
#include <set>
#include <stdio.h>
using namespace sm8750torch;
struct Fake {
    uint8_t reg[256] = {}; unsigned writes=0, reads=0; bool corrupt=false;
    uint8_t hotAtLowest = 0, thrsh1Lowered = 0xff;   // STATUS2 bits the module reports with both thresholds at their lowest
    static bool read(void *p, uint8_t r, uint8_t *v, unsigned n) {
        auto &f=*static_cast<Fake *>(p); ++f.reads;
        memcpy(v,f.reg+r,n); if (f.corrupt && r==kRegItarget0) *v ^= 1;
        if (r==kRegStatus2 && n==1 && f.hotAtLowest && f.reg[kRegThermThrsh2]==0) { *v |= f.hotAtLowest; f.thrsh1Lowered = f.reg[kRegThermThrsh1]; }
        return true;
    }
    static bool write(void *p,uint8_t r,uint8_t v) {
        auto &f=*static_cast<Fake *>(p); ++f.writes; f.reg[r]=v; return true;
    }
    Bus bus() { return {this,read,write}; }
};
// The shared SPMI lock with a mark for "interrupts off": in there a page that is not mapped yet must not be touched.
bool gMasked=false;
Sm8750SpmiWords gWords={};
uintptr_t mask(void *) { const bool was=gMasked; gMasked=true; return was; }
void unmask(void *,uintptr_t was) { gMasked=was!=0; }
uint64_t self(void *) { return 1; }
void spin(void *) {}
const Sm8750SpmiLockOps gLockOps={nullptr,mask,unmask,self,spin,nullptr};
Sm8750SpmiLock gLock={&gWords,1,0,&gLockOps,0,0,0,0,0,0,0,0,0,0,0,0,0,0};
// The arbiter: bus 0 holds the flash module twice (APID 7 another EE's, APID 1500 ours); every channel runs the real command words.
struct Arbiter {
    Fake module; uint32_t ver=0x80000000; uint32_t owner=0; int channelApid=1500; unsigned chnlWrites=0, stray=0;
    uint32_t data[2]={}, wdata=0; std::set<uint64_t> pages; uint64_t unmappable=0;
    static bool map(void *p, uint64_t pa) {
        auto &a=*static_cast<Arbiter *>(p); if (a.unmappable && pa>=a.unmappable) return false;
        assert(!gMasked || a.pages.count(pa>>12)); a.pages.insert(pa>>12); return true;
    }
    static uint32_t rd(void *p, uint64_t pa) {
        auto &a=*static_cast<Arbiter *>(p); using namespace sm8850spmi; map(p,pa);
        if (pa==kCore) return a.ver;
        if (pa==kCore+4 || pa==kCore+8) return 2048;
        if (pa>=kMap && pa<kMap+0x8000) { const unsigned i=unsigned(pa-kMap)/4; return i==7 || i==1500 ? kPpid : i<1600 ? 0x100u+(i&0x7f) : 0; }
        if (pa>=kBus0Owner && pa<kBus0Owner+0x8000) return (pa-kBus0Owner)/4==1500 ? a.owner : 3;
        const uint32_t off=uint32_t(pa&0x1f);
        return off==0x08 ? 1u : off==0x18 ? a.data[0] : off==0x1c ? a.data[1] : 0;
    }
    static void wr(void *p, uint64_t pa, uint32_t v) {
        auto &a=*static_cast<Arbiter *>(p); using namespace sm8850spmi; map(p,pa);
        const bool chnl=pa>=kChnls; const uint64_t base=chnl ? kChnls+0x200ull*1500 : kObsv+0x20ull*1500;
        if (pa<base || pa>=base+0x20) { ++a.stray; return; }
        const uint32_t off=uint32_t(pa-base); if (off==0x10) a.wdata=v; if (off) return;
        const unsigned op=v>>27, reg=(v>>4)&0xff, n=(v&7)+1; uint8_t b[8]={};
        if (op==0) { assert(chnl && n==1); ++a.chnlWrites; Fake::write(&a.module,uint8_t(reg),uint8_t(a.wdata)); return; }
        assert(op==1);
        for (unsigned i=0;i<n;++i) b[i]=a.module.reg[(reg+i)&0xff];
        if (chnl && a.channelApid!=1500) b[0]^=0x10;   // the channel reaches some other peripheral
        memcpy(a.data,b,8);
    }
    static void delay(void *, unsigned) {}
    sm8850spmi::Io io() { return {this,map,rd,wr,delay}; }
    Arbiter() { module.reg[kRegType]=kTypeFlash; module.reg[kRegSubtype]=kSubtype4ch; }
};
void arbiter() {
    Arbiter a; SpmiPort port;
    assert(!port.pmic.open(a.io(),kPpid) && port.pmic.apid==1500 && port.pmic.owner==0);
    assert(port.pmic.type==kTypeFlash && port.pmic.subtype==kSubtype4ch);
    assert(!portBus(port).write && !port.pmic.write(kRegModuleEn,0x80) && !a.chnlWrites);   // nothing before the gate
    assert(!port.pmic.allowWrites() && !a.chnlWrites);
    const Survey s=survey(portBus(port)); assert(!writeRefusal(s,port.pmic.apid,port.pmic.owner));
    Torch t(portBus(port)); assert(t.request(1,200,0).lit && a.module.reg[kRegChanEn]==0x09 && a.module.reg[kRegItarget0]==19);
    assert(t.request(2,0,0).steps.ok && !a.module.reg[kRegChanEn] && !a.stray && a.chnlWrites==a.module.writes);
    Arbiter foreign; foreign.owner=2; SpmiPort f;
    assert(!f.pmic.open(foreign.io(),kPpid) && f.pmic.allowWrites() && !f.pmic.writable());
    Arbiter aliased; aliased.channelApid=9; SpmiPort g;
    assert(!g.pmic.open(aliased.io(),kPpid) && g.pmic.allowWrites() && !g.pmic.write(kRegModuleEn,0x80) && !aliased.chnlWrites);
    Arbiter noObsv; noObsv.unmappable=sm8850spmi::kObsv; SpmiPort m; assert(m.pmic.open(noObsv.io(),kPpid) && m.pmic.apid<0);
    Arbiter noChnl; noChnl.unmappable=sm8850spmi::kChnls; SpmiPort n;
    assert(!n.pmic.open(noChnl.io(),kPpid) && n.pmic.allowWrites() && !n.pmic.writable());
    assert(gLock.takes && !gMasked);
    Arbiter old; old.ver=0x70000000; SpmiPort h; assert(h.pmic.open(old.io(),kPpid));
    SpmiPort none; assert(none.pmic.open(a.io(),0xabc) && none.pmic.apid<0);
}
int main() {
    sm8750_spmi_host_lock=&gLock;
    arbiter();
    static_assert(kDefaultLevel==0 && kOnMa==500 && kHardMaxMa==500);
    static_assert(kLampChannelMask==0x09 && kLampChannels==2);
    Fake f; Controller c(f.bus());
    for (unsigned ma=10;ma<=500;ma+=10) {
        auto r=c.on(itargetForMa(ma),clampForMa(500));
        assert(r.ok && r.writes==r.readbacks && f.reg[kRegChanEn]==0x09);
        assert(f.reg[kRegItarget0]==ma/10-1 && f.reg[kRegItarget0+3]==ma/10-1);
        assert(!f.reg[kRegItarget0+1] && !f.reg[kRegItarget0+2]);   // the pair without an LED is never driven
        assert(maForItarget(itargetForMa(ma))==ma);
    }
    f.corrupt=true; assert(!c.on(19,49).ok); f.corrupt=false;
    auto off=c.off(); assert(off.ok && off.writes==off.readbacks && !f.reg[kRegChanEn]);
    Torch torch(f.bus());
    assert(torch.request(1,400,1).lit);
    f.reg[kRegStatus2]=kSts2Otst1;
    assert(!torch.poll(2).lit && !f.reg[kRegChanEn]);
    Fake hot; hot.reg[kRegStatus2]=kSts2Otst2; Torch guarded(hot.bus());
    assert(!guarded.request(1,400,1).lit);
    Fake shorted; shorted.reg[kRegStatus1]=1; Torch fault(shorted.bus());
    assert(!fault.request(1,400,1).lit && !shorted.reg[kRegChanEn]);
    // Open channels are not a trip.
    Fake open; open.reg[kRegStatus1]=0x28; open.reg[kRegIntRtSts]=0x49; Torch half(open.bus());
    assert(half.request(1,kOnMa,0).lit && half.poll(1000).lit && open.reg[kRegChanEn]==0x09);
    // No duration: lit until turned off, at the rated current when none is asked for.
    Fake idle; Torch steady(idle.bus());
    assert(steady.request(1,kOnMa,0).lit && steady.poll(1000000).lit && steady.ma()==kOnMa);
    // Warm at the lowest thresholds: the thresholds go back as found.
    Fake warm; warm.reg[kRegThermThrsh1]=5; warm.reg[kRegThermThrsh2]=4; warm.hotAtLowest=kSts2Otst2; Torch derated(warm.bus());
    auto lit=derated.request(1,kOnMa,0);
    assert(lit.lit && lit.ma==500 && lit.ceilingMa==500 && warm.reg[kRegThermThrsh1]==5 && warm.reg[kRegThermThrsh2]==4);
    assert(warm.thrsh1Lowered==0);
    Fake v01; v01.hotAtLowest=kSts2Otst1; Torch older(v01.bus()); Survey s01; s01.revision=kRevisionV0p1; older.checkBootState(0,s01);
    assert(older.request(1,kOnMa,0).ma==kOnMa && v01.thrsh1Lowered==kOtst1MinV0p1);
    puts("torch: PASS");
}
