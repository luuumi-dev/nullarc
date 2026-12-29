"""Static checks on the real kext and boot scripts. No Apple ABI emulation."""
from pathlib import Path
import unittest
import subprocess
import tempfile
from test_native_bo_lifetime import method

root = Path(__file__).resolve().parents[1]
source = (root / 'src/phxaccel/accel/nvrm-accel.cpp').read_text()
start = source.split('virtual bool start(IOService *provider)', 1)[1].split('virtual void stop(', 1)[0]
watch = (root / 'tools/phxctl/phxclaimwatch.sh').read_text()


class Start(unittest.TestCase):
    def test_publication_order(self):
        order = ['fRegLock = IOLockAlloc()', 'removeProperty("MetalPluginName")',
                 'bool r = IOGraphicsAccelerator2::start(provider)', 'fCarriers[i] = c',
                 '!publishOwner()', 'enableFromHook("start")', 'fFBNote = addMatchingNotification',
                 '__atomic_store_n(&fClientsReady, true', 'registerService();',
                 'nvaccelStage(r ? 23 : 24']
        offsets = [start.index(token) for token in order]
        self.assertEqual(offsets, sorted(offsets))
        self.assertEqual(start.count('registerService();'), 1)
        self.assertIn('__atomic_load_n(&fClientsReady, __ATOMIC_ACQUIRE)', source)
        self.assertIn('__atomic_store_n(&fClientsReady, false', source)

    def test_config_trace(self):
        config = source.split('void populateAccelConfig(', 1)[1].split('configureDevice(', 1)[0]
        self.assertNotIn('cfg+', config)
        for step, name in [(30, 'Begin'), (31, 'Returned'), (32, 'Rejected')]:
            self.assertIn(f'kNmxStartConfig{name} = {step}', source)
            self.assertIn(f'nvaccelStartStep(kNmxStartConfig{name})', config)
            self.assertIn(f"{step}) start_name='config-", watch)

    def test_config_writes(self):
        body = method(source, 'void populateAccelConfig(')
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#define NMX_ACCEL
#define ALOG(...) ((void)0)
#define APPLE_KEXT_OVERRIDE
class IOAccelConfig;
constexpr unsigned kNvMaxFB = 8;
enum { kNmxStartConfigBegin, kNmxStartConfigReturned, kNmxStartConfigRejected };
bool fConfigRejected = false;
int step;
void nvaccelStartStep(int s) { step = s; }
''' + body + r'''
int main() {
    alignas(4096) unsigned char page[8192];
    memset(page, 0xAA, sizeof(page));
    populateAccelConfig(nullptr);
    assert(step == kNmxStartConfigRejected);
    for (unsigned offset : {1u, 4096u-0x60u}) {
        populateAccelConfig(reinterpret_cast<IOAccelConfig *>(page + offset));
        assert(step == kNmxStartConfigRejected);
    }
    for (auto v : page) assert(v == 0xAA);
    auto *p = page + 4096 - 0x68;
    populateAccelConfig(reinterpret_cast<IOAccelConfig *>(p));
    assert(step == kNmxStartConfigReturned);
    assert(p[0x28] == kNvMaxFB && p[0x64] == 0x4B);
    assert(p[0x2c] == 0xAA && p[-1] == 0xAA && p[0x68] == 0xAA);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'config'
            subprocess.run(['c++', '-std=c++17', '-include', 'initializer_list',
                            '-x', 'c++', '-', '-o', str(exe)], input=code, text=True, check=True)
            subprocess.run([str(exe)], check=True)

    def test_kernel_callbacks(self):
        # Compile production bodies against deterministic allocation and callback stubs.
        driver = method(source, 'uint64_t  getStampMemory(') + method(source, 'static void enableFromHook(')
        claim = method((root / 'src/phxbringup/PhxBringup.cpp').read_text(), 'IOReturn PhxBringup::claimAccel()')
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstring>
#define APPLE_KEXT_OVERRIDE
#define IOLog(...) ((void)0)
using SInt32 = int;
using IOReturn = int;
int gClaimStage;
constexpr int kIOReturnSuccess=0, kIOReturnError=1, kIOReturnNotReady=2;
constexpr int kIODirectionInOut=1, kIOMemoryPhysicallyContiguous=2;
constexpr bool kOSBooleanTrue=true;
struct PCI {
    bool allow=false;
    bool getProperty(const char*) { return false; }
    int calls=0;
    bool setProperty(const char*,bool) { return allow; }
    void registerService() { ++calls; }
};
struct PhxBringup {
    PCI *pci=nullptr;
    bool ready=false, ownsClaim=false;
    bool gpuReady() { return ready; }
    int claimAccel();
};
''' + claim + r'''
int mode=0, releases=0, completes=0;
struct IOBufferMemoryDescriptor {
    char data[16384];
    static IOBufferMemoryDescriptor *inTaskWithOptions(int,int,int,int) {
        return mode==1 ? nullptr : new IOBufferMemoryDescriptor;
    }
    int prepare() { return mode==2 ? 1 : 0; }
    char *getBytesNoCopy() { return mode==3 ? nullptr : data; }
    void complete() { ++completes; }
    void release() { ++releases; delete this; }
};
constexpr int kernel_task=0;
struct NVAccel {
    static NVAccel *current;
    struct Active { NVAccel *ptr=current; };
    IOBufferMemoryDescriptor *fStamps=nullptr;
    bool fStopping=false, fEnabling=false;
    unsigned fEnableCount=0, entered=0;
    void enableAccelerator() { assert(++entered<3); enableFromHook("nested"); }
    void setProperty(const char*, const char*) {}
    void setProperty(const char*, unsigned, int) {}
''' + driver + r'''
};
NVAccel *NVAccel::current=nullptr;
int main() {
    PCI pci;
    PhxBringup hw;
    hw.pci=&pci;
    assert(hw.claimAccel()==2 && gClaimStage==8 && !pci.calls);
    hw.ready=true;
    assert(hw.claimAccel()==1 && gClaimStage==9 && !pci.calls);
    pci.allow=true;
    assert(hw.claimAccel()==0 && gClaimStage==7 && pci.calls==1 && hw.ownsClaim);
    NVAccel a;
    NVAccel::current=&a;
    a.enableFromHook("start");
    assert(a.entered==1 && a.fEnableCount==1 && !a.fEnabling);
    a.enableFromHook("next");
    assert(a.entered==2 && a.fEnableCount==2);
    a.fStopping=true;
    a.enableFromHook("stop");
    assert(a.entered==2);
    unsigned n=9;
    for (mode=1; mode<=3; ++mode)
        assert(!a.getStampMemory(&n) && !n && !a.fStamps);
    assert(releases==2 && completes==1);
    mode=0;
    auto first=a.getStampMemory(&n);
    assert(first && n==4096 && first==a.getStampMemory(nullptr));
    for (char c : a.fStamps->data) assert(!c);
    a.fStamps->complete();
    a.fStamps->release();
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'callbacks'
            subprocess.run(['c++', '-std=c++17', '-x', 'c++', '-', '-o', str(exe)],
                           input=code, text=True, check=True)
            subprocess.run([str(exe)], check=True)

    def test_teardown(self):
        workers = method(source, 'void stopWorkers()')
        for note in ['fFBNote', 'fIntelNote']:
            self.assertLess(workers.index(note + '->remove()'), workers.index('drainCall(fPubCall)'))
        for call in ['fPubCall', 'fHeadlessCall', 'fFanCall']:
            self.assertIn('drainCall(' + call + ')', workers)
        self.assertIn('if (!fCarriers[0] || !publishOwner())', start)
        self.assertLess(start.index('if (!fFBNote)'), start.index('registerService();'))

    def test_preflight_and_drain(self):
        fb = (root / 'src/phxaccel/accel/phxfb.cpp').read_text()
        init = method(fb, 'bool PhxAMDFB::start(IOService *provider)')
        self.assertLess(init.index('!setProperty("IOFBDependentID"'), init.index('!IOFramebuffer::start(provider)'))
        self.assertIn('!fVa || !fVblTimer || !fConnCall || !IOFramebuffer::start(provider)', init)
        stop = method(fb, 'void PhxAMDFB::stop(IOService *provider)')
        self.assertLess(stop.index('drainTimers()'), stop.index('OSSafeReleaseNULL(fBlMap)'))
        bringup = (root / 'src/phxbringup/PhxBringup.cpp').read_text()
        init = method(bringup, 'bool PhxBringup::start(IOService *provider)')
        self.assertLess(init.index('!smuLock || !gpuLock || !waitLock || !hangCall'), init.index('pci->retain()'))

    def test_console_bar_bounds(self):
        fb = (root / 'src/phxaccel/accel/phxfb.cpp').read_text()
        init = method(fb, 'bool PhxAMDFB::start(IOService *provider)')
        self.assertNotIn('getDeviceMemoryWithIndex', init)
        self.assertIn('getDeviceMemoryWithRegister(kIOPCIConfigBaseAddress0)', init)
        self.assertIn('withSubRange(bar0, 0, probeBytes)', init)
        self.assertIn('fSurfMap->getLength() < frameBytes', init)
        checks = [line.strip().split('if (', 1)[1].split(')', 1)[0]
                  for line in init.splitlines()
                  if 'length > UINT64_MAX - aperture' in line or 'base - aperture > length - frameBytes' in line]
        self.assertEqual(len(checks), 2)
        code = """
#include <stdint.h>
bool fits(uint64_t aperture, uint64_t length, uint64_t base, uint64_t frameBytes) {
    return !(%s) && !(%s);
}
int main() {
    return !fits(4096, 8192, 8192, 4096) || fits(4096, 8192, 8192, 4097)
        || fits(4096, 8192, 0, 4096) || fits(4096, 8192, 4096, 8193)
        || fits(UINT64_MAX - 4095, 8192, UINT64_MAX - 4095, 4096);
}
""" % tuple(checks)
        with tempfile.TemporaryDirectory() as d:
            exe = str(Path(d) / 'bounds')
            subprocess.run(['c++', '-x', 'c++', '-', '-o', exe], input=code, text=True, check=True)
            subprocess.run([exe], check=True)

    def test_stop_and_probe(self):
        self.assertNotIn('nvaccelRegisterStageOid()', source.split('virtual IOService *probe(', 1)[1].split('virtual bool start(', 1)[0])
        self.assertLess(start.index('nmxgpu-claimed'), start.index('nvaccelRegisterStageOid()'))
        stop = method(source, 'virtual void stop(IOService *provider)')
        self.assertLess(stop.index('stopWorkers()'), stop.index('c->detach(this)'))
        self.assertIn('c->getProvider() == this', stop)
        self.assertNotIn('c->release()', stop)
        self.assertIn('while (!thread_call_free(call))', method(source, 'static void drainCall('))

    def test_rearm_respects_recovery(self):
        script = (root / 'tools/phxctl/phxboot-rearm.sh').read_text()
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            script = (script.replace('/Users/Shared/gpu', tmp)
                      .replace('/var/db/phxboot.pending', tmp + '/pending')
                      .replace('/var/log/phxboot-rearm.log', tmp + '/log'))
            mock = """
stat() { echo nick; }
pgrep() { return 0; }
nvram() {
    [ "$1" != phxfb-boot ] || return 1
    echo "$1" >> "$G/writes"
}
"""
            (d / 'phxboot-m2').touch()
            for marker in ('pending', 'phxboot-off'):
                path = d / marker
                path.touch()
                subprocess.run(['/bin/bash', '-c', mock + script], check=True)
                self.assertTrue(path.exists())
                self.assertFalse((d / 'writes').exists())
                path.unlink()
            subprocess.run(['/bin/bash', '-c', mock + script], check=True)
            self.assertIn('phxfb-boot=1', (d / 'writes').read_text())

    def test_bringup_diagnostics(self):
        bringup = (root / 'src/phxbringup/PhxBringup.cpp').read_text()
        oids = bringup.split('kBringupOids[] = {', 1)[1].split('};', 1)[0].split(',')
        names = [entry.strip() for entry in oids if entry.strip()]
        self.assertEqual(len(names), len(set(names)))
        self.assertGreaterEqual(len(names), 50)
        for action in ('register', 'unregister'):
            self.assertIn('for (auto *oid : kBringupOids) sysctl_' + action + '_oid(oid)', bringup)
        poll = method(bringup, 'void PhxBringup::hangCheck()')
        self.assertNotIn('rreg(', poll)
        self.assertLess(poll.index('phxQueueNeedsPoll(q)'), poll.index('queueFence(q)'))
        self.assertLess(poll.index('queueFence(q)'), poll.index('phxQueueHangAction('))
        sample = method(bringup, 'void PhxBringup::hangRegsLocked(')
        self.assertLess(sample.index('!gq[0].ready || !gq[1].ready'), sample.index('rreg('))

    def test_pipe_registration(self):
        code = r"""
#include <cassert>
#include <cstdint>
#include <cstddef>
#define ALOG(...) ((void)0)
struct IOService {
    bool inactive=false;
    bool isInactive(){return inactive;}
    bool metaCast(const char*){return true;}
};
using IOFramebuffer=IOService;
struct DM {
    char padding[0x88]{};
    void *slots[16]{};
    unsigned count=0, calls=0, mode=0;
    bool *stopping=nullptr;
    unsigned getFramebufferCount(){return count;}
    bool found_framebuffer(IOService *fb){
        ++calls;
        if(mode==1)return false;
        if(mode==4)*stopping=true;
        slots[count++]=mode==2?nullptr:(mode==3?fb+1:fb);
        return true;
    }
};
static_assert(offsetof(DM,count)==0x108);
struct Client {
    static constexpr unsigned kNvMaxFB=1;
    IOService heads[2], *fFB=heads, *fFBs[1]={heads};
    DM machine, *fDM=&machine;
    bool fStopping=false, fClientsReady=true, fPipeFailed=false, gNvIgpu=false;
    unsigned gNvHeadsPublished=1, fFBRegistered=0, gNvHeadsRegistered=0;
    unsigned gNvHeadsPiped=0,gNvAccelArmed=0, deliveries=0;
    void deliverModeChange(){++deliveries;}
    void onCountGrewLocked(){deliverModeChange();gNvAccelArmed=1;}
    IOService *pipeFramebuffer(void *p,unsigned*){return (IOService*)p;}
""" + method(source,'unsigned registerPendingLocked(') + method(source,'bool registerFramebufferLocked(') + r"""
};
int main(){
    for(unsigned m=1;m<=4;++m){
        Client c; c.machine.mode=m; c.machine.stopping=&c.fStopping;
        assert(!c.registerFramebufferLocked(3));
        assert(!c.gNvAccelArmed && !c.deliveries && !c.fFBRegistered);
        assert(c.machine.count==(m!=1));
        c.machine.mode=0;
        assert(c.registerFramebufferLocked(1)==(m==1));
        assert(c.machine.calls==(m==1?2:1));
    }
    Client c;
    assert(c.registerFramebufferLocked(1) && c.registerFramebufferLocked(2));
    assert(c.machine.calls==1 && c.deliveries==1);
    assert(c.registerFramebufferLocked(3) && c.deliveries==2);
    Client existing; existing.machine.slots[0]=existing.fFB; existing.machine.count=1;
    assert(existing.registerFramebufferLocked(1) && !existing.machine.calls);
    Client closed; closed.fClientsReady=false;
    assert(!closed.registerFramebufferLocked(1) && !closed.machine.calls);
    Client full; full.machine.count=17;
    assert(!full.registerFramebufferLocked(1) && !full.machine.calls);
}
"""
        with tempfile.TemporaryDirectory() as d:
            exe = Path(d) / 'pipe'
            subprocess.run(['c++','-std=c++17','-x','c++','-','-o',str(exe)],
                           input=code,text=True,check=True)
            subprocess.run([str(exe)],check=True)

    def test_legacy_pipe_abi(self):
        headers = root / 'src/phxaccel/accel/iofam'
        legacy = (headers / 'IOAccelLegacyDisplayPipe.h').read_text()
        for name in ('init', 'free', 'displayModeWillChange', 'displayModeDidChange',
                     'framebuffer_will_power_off', 'framebuffer_did_power_on'):
            self.assertRegex(legacy, r'\b' + name + r'\([^)]*\) APPLE_KEXT_OVERRIDE')
        for cls in ('IOAccelDisplayMachine','IOAccelLegacyDisplayMachine'):
            self.assertIn('bool found_framebuffer(', (headers / (cls + '.h')).read_text())
        self.assertIn('IOAccelLegacyDisplayPipe::init(', method(source, 'bool NVDisplayPipe::init('))
        self.assertIn('for (auto *oid : kAccelOids) sysctl_unregister_oid(oid)', source)

    def test_failure_is_not_ready(self):
        self.assertIn('24) accel_name=start-failed', watch)
        boot = (root / 'tools/phxctl/phxboot.sh').read_text()
        self.assertIn('gpu_fail "NMXAccel start failed (stage 24)"', boot)
        self.assertIn('if [ "$NMX_STAGE" = 23 ]; then', boot)


if __name__ == '__main__':
    unittest.main()
