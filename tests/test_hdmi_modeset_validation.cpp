#include "phx_dcn314_modeset.h"
#include <cassert>
#include <cstdint>
#include <initializer_list>

struct Fake { unsigned writes=0, delays=0; };
static uint32_t readReg(void *, uint32_t) { return 0; }
static void writeReg(void *p, uint32_t, uint32_t) { static_cast<Fake *>(p)->writes++; }
static uint32_t readVram(void *, uint64_t) { return 0; }
static void writeVram(void *p, uint64_t, uint32_t) { static_cast<Fake *>(p)->writes++; }
static void delay(void *p, unsigned) { static_cast<Fake *>(p)->delays++; }
int main() {
    Fake fake;
    phxdcn314::Io io{readReg,writeReg,delay,&fake};
    phxdmubinbox::Io dio{}; phxdmubinbox::Inbox inbox{};
    phxdcn314::DpmsCtx ctx(io,dio,&inbox,phxdmubcmd::Signal::Dvi,148500);
    phxtiming::Mode mode{148500,1920,88,44,2200,1080,4,5,1125,true,true};
    const PhxDmlVal empty[]={{nullptr,0}};
    // An incomplete DML plan must leave the live display untouched.
    auto r=phxdcn314::modeset(ctx,mode,empty,phxdmubcmd::Signal::Hdmi);
    assert(r.frontEnd==phxdcn314::Result::BadPlan && fake.writes==0 && fake.delays==0);
    r=phxdcn314::modeset(ctx,mode,nullptr,phxdmubcmd::Signal::Hdmi);
    assert(r.frontEnd==phxdcn314::Result::BadPlan && fake.writes==0);
    // A valid mode still needs a complete, located firmware command channel.
    r=phxdcn314::modeset(ctx,mode,kDml60,phxdmubcmd::Signal::Hdmi);
    assert(r.frontEnd==phxdcn314::Result::BadPlan && fake.writes==0 && fake.delays==0);
    assert(ctx.dmub==phxdmubinbox::Status::NotReady);
    ctx.dio={readReg,writeReg,readVram,writeVram,delay,&fake};
    ctx.ib=nullptr;
    r=phxdcn314::modeset(ctx,mode,kDml60,phxdmubcmd::Signal::Hdmi);
    assert(fake.writes==0 && fake.delays==0);
    ctx.ib=&inbox;
    for (unsigned capacity : {0u,64u,129u,128u}) {
        inbox.capacity=capacity;
        r=phxdcn314::modeset(ctx,mode,kDml60,phxdmubcmd::Signal::Hdmi);
        assert(r.frontEnd==phxdcn314::Result::BadPlan && fake.writes==0 && fake.delays==0);
    }
    auto bad=mode; bad.hTotal=0;
    r=phxdcn314::modeset(ctx,bad,kDml60,phxdmubcmd::Signal::Hdmi);
    assert(r.frontEnd==phxdcn314::Result::BadPlan && fake.writes==0);
    bad=mode; bad.vFrontPorch=UINT32_MAX;
    r=phxdcn314::modeset(ctx,bad,kDml60,phxdmubcmd::Signal::Hdmi);
    assert(r.frontEnd==phxdcn314::Result::BadPlan && fake.writes==0);
    bad=mode; bad.hTotal=32769;
    r=phxdcn314::modeset(ctx,bad,kDml60,phxdmubcmd::Signal::Hdmi);
    assert(r.frontEnd==phxdcn314::Result::BadPlan && fake.writes==0);

    // A complete path: DMUB ready. Without the OTG lock nothing is written and the pipe stays blanked.
    struct RegFake { unsigned writes=0, delays=0; struct { uint32_t a, v; } r[4]; unsigned n=0; };
    auto rr=[](void *p, uint32_t a) { auto *f=static_cast<RegFake *>(p); for (unsigned i=0;i<f->n;i++) if (f->r[i].a==a) return f->r[i].v; return 0u; };
    auto rw=[](void *p, uint32_t, uint32_t) { static_cast<RegFake *>(p)->writes++; };
    auto rv=[](void *, uint64_t) { return 0u; };
    auto rwv=[](void *p, uint64_t, uint32_t) { static_cast<RegFake *>(p)->writes++; };
    auto rd=[](void *p, unsigned) { static_cast<RegFake *>(p)->delays++; };
    RegFake full;
    full.r[full.n++]={phxdcn314::kDmcubScratch0.addr, 3};                      // dal_fw | mailbox_rdy
    full.r[full.n++]={phxdcn314::kDmcubEnable.addr, phxdcn314::kDmcubEnable.mask};
    phxdcn314::Io fio{rr,rw,rd,&full};
    phxdmubinbox::Io fdio{rr,rw,rv,rwv,rd,&full};
    phxdmubinbox::Inbox inbox1{}; inbox1.capacity=128;
    phxdcn314::DpmsCtx c1(fio,fdio,&inbox1,phxdmubcmd::Signal::Dvi,148500);
    auto locked=phxdcn314::modeset(c1,mode,kDml60,phxdmubcmd::Signal::Hdmi);
    assert(locked.timingOk && locked.frontEnd==phxdcn314::Result::LockTimeout && !locked.unblanked);
    // Lock granted but VACTIVE never observed: the plan was written, so the frame is unblanked and the timeout reported.
    full.r[full.n++]={phxdcn314::kOtgLockStatus.addr, 0xffffffffu};
    phxdmubinbox::Inbox inbox2{}; inbox2.capacity=128;
    phxdcn314::DpmsCtx c2(fio,fdio,&inbox2,phxdmubcmd::Signal::Dvi,148500);
    auto vto=phxdcn314::modeset(c2,mode,kDml60,phxdmubcmd::Signal::Hdmi);
    assert(vto.timingOk && vto.frontEnd==phxdcn314::Result::VactiveTimeout && vto.unblanked);
    full.r[full.n++]={phxdcn314::kOtgVActiveDisp.addr, 0xffffffffu};
    phxdmubinbox::Inbox inbox3{}; inbox3.capacity=128;
    phxdcn314::DpmsCtx c3(fio,fdio,&inbox3,phxdmubcmd::Signal::Dvi,148500);
    auto ok=phxdcn314::modeset(c3,mode,kDml60,phxdmubcmd::Signal::Hdmi);
    assert(ok.timingOk && ok.frontEnd==phxdcn314::Result::Ok && ok.unblanked);
}
