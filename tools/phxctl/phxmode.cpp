// phxmode.cpp — runtime DCN 3.1.4 modeset trigger for the Chuwi 8745HS (Radeon 780M) HDMI pipe (OTG0/DIG0/PHY A).
// Reuses nullarc's header-only modeset infrastructure (src/amd). Talks to PhxBringup's user client for reg/VRAM access.
// Subcommands:
//   status                      DMUB / OTG0 / DIG0 / HPD diagnostics
//   start <vbios.bin>           load driver DMUB firmware state (after `phxctl loadfw dcn_3_1_4_dmcub.bin 256 350368 51 0x900000`)
//   edid                        read monitor EDID over DDC1, list modes
//   surface <fb_mc_hex> <w> <h> program HUBP0 viewport/pitch/address (under OTG lock)
//   modeset <WxH@Hz> <fb_mc_hex>  full modeset (SCDC + AVI + timing + clocks) and set the 4K surface
// Run as root with phxdebug=1. NOTHING here is persistent; a reboot restores GOP's mode.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <unistd.h>
#include <fcntl.h>
#include <IOKit/IOKitLib.h>
#include "phx_dcn314_modeset.h"
#include "phx_dcn_timing.h"
#include "phx_dml314_plans.h"
#include "phx_dcn_i2c.h"
#include "phx_hdmi_avi.h"

#define UC_TYPE 0x4E34384Eu
enum { SEL_HELLO=0, SEL_READREGS=2, SEL_DBG_VRAM_READ=102, SEL_DBG_WRITE_REG=108, SEL_DBG_VRAM_WRITE=109 };
static io_connect_t conn;
static uint64_t VRAM_SIZE = 8ull*1024*1024*1024;   // 8G UMA; bounds inbox locate
static const uint64_t FB_MC_BASE = 0x8000000000ull;

static int open_kext(void){
   io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
   if(!s){ fprintf(stderr,"PhxBringup not found\n"); return -1; }
   kern_return_t kr = IOServiceOpen(s, mach_task_self(), UC_TYPE, &conn); IOObjectRelease(s);
   if(kr){ fprintf(stderr,"IOServiceOpen 0x%08x\n",kr); return -1; }
   uint64_t in[2]={1,0},out[4]; uint32_t n=4;
   kr=IOConnectCallScalarMethod(conn,SEL_HELLO,in,2,out,&n);
   if(kr){ fprintf(stderr,"Hello 0x%08x\n",kr); return -1; }
   return 0;
}
static uint32_t uc_rd(uint32_t reg){ uint64_t in[3]={reg,1,0xFFFFFFFFull}; uint32_t v=0; size_t sz=4;
   IOConnectCallMethod(conn,SEL_READREGS,in,3,NULL,0,NULL,NULL,&v,&sz); return v; }
static void uc_wr(uint32_t reg,uint32_t val){ uint64_t in[2]={reg,val},out[1]={0}; uint32_t n=1;
   IOConnectCallScalarMethod(conn,SEL_DBG_WRITE_REG,in,2,out,&n); }
static uint32_t uc_vr(uint64_t off){ uint64_t in[2]={off,1}; uint32_t v=0; size_t sz=4;
   IOConnectCallMethod(conn,SEL_DBG_VRAM_READ,in,2,NULL,0,NULL,NULL,&v,&sz); return v; }
static void uc_vw(uint64_t off,uint32_t v){ uint64_t in[2]={off,v}; IOConnectCallScalarMethod(conn,SEL_DBG_VRAM_WRITE,in,2,NULL,NULL); }

// Io / dio callbacks
static uint32_t cb_rd(void*,uint32_t r){ return uc_rd(r); }
static void cb_wr(void*,uint32_t r,uint32_t v){ uc_wr(r,v); }
static void cb_dly(void*,unsigned us){ usleep(us); }
static uint32_t cb_vr(void*,uint64_t o){ return uc_vr(o); }
static void cb_vw(void*,uint64_t o,uint32_t v){ uc_vw(o,v); }
// DDC1 hardware adapter
struct Hw { uint32_t rd(uint32_t r){return uc_rd(r);} void wr(uint32_t r,uint32_t v){uc_wr(r,v);} void delayUs(uint32_t us){usleep(us);} };
static Hw hw;
// SCDC over DDC1 (0x54)
static bool scdc_read(void*,uint8_t off,uint8_t*val){ phxi2c::Ddc1<Hw> d(hw); return d.readAt(0x54,off,val,1)==phxi2c::kOk; }
static bool scdc_write(void*,const uint8_t*data,unsigned len){ phxi2c::Ddc1<Hw> d(hw); return d.write(0x54,data,len)==phxi2c::kOk; }

static void status(void){
   printf("DMCUB_CNTL 0x%08x SCRATCH0 0x%08x (dal_fw=%d mailbox=%d)\n", uc_rd(0x36b6), uc_rd(0x36a3), uc_rd(0x36a3)&1, (uc_rd(0x36a3)>>1)&1);
   printf("inbox1 base 0x%08x size 0x%x wptr 0x%x rptr 0x%x\n", uc_rd(0x3694),uc_rd(0x3695),uc_rd(0x3696),uc_rd(0x3697));
   printf("OTG0 H_TOTAL 0x%08x V_TOTAL 0x%08x CONTROL 0x%08x\n", uc_rd(0x4fea),uc_rd(0x4fef),uc_rd(0x5001));
   printf("DIG0 FE 0x%08x BE 0x%08x | DIG1 FE 0x%08x BE 0x%08x\n", uc_rd(0x554b),uc_rd(0x5571),uc_rd(0x564b),uc_rd(0x5671));
   printf("HUBP0 viewport 0x%08x pitch 0x%08x addr 0x%08x%08x\n", uc_rd(0x3aaa),uc_rd(0x3ac7),uc_rd(0x3acb),uc_rd(0x3aca));
}

// signal-path diagnostics: PHY A PLL, pixel rate/div, HDMI scrambling, DIG FIFO error, DIG BE mode
static void diag(FILE* o){
   fprintf(o,"PHYPLLA_RESYNC(0x100)=0x%08x OTG0_PIXRATE(0x140)=0x%08x RATEDIV(0x12f)=0x%08x\n", uc_rd(0x100),uc_rd(0x140),uc_rd(0x12f));
   fprintf(o,"DIG0_HDMI_CTRL(0x5554)=0x%08x [scramble=%d clkrate=%d] DIG_FIFO(0x5551)=0x%08x [err=%d]\n",
      uc_rd(0x5554),(uc_rd(0x5554)>>1)&1,(uc_rd(0x5554)>>2)&1, uc_rd(0x5551),(uc_rd(0x5551)>>28)&3);
   fprintf(o,"DIG0_FE(0x554b)=0x%08x BE(0x5571)=0x%08x [mode=%d] BE_EN(0x5572)=0x%08x\n",
      uc_rd(0x554b),uc_rd(0x5571),(uc_rd(0x5571)>>16)&7,uc_rd(0x5572));
   fprintf(o,"OTG0 H_TOTAL=0x%x V_TOTAL=0x%x CONTROL=0x%08x FRAMECOUNT(0x500c)=0x%x\n",
      uc_rd(0x4fea),uc_rd(0x4fef),uc_rd(0x5001),uc_rd(0x500c));
   uint8_t tmds=0xff, sink=0; phxi2c::Ddc1<Hw> d(hw);
   d.readAt(0x54,0x01,&sink,1); d.readAt(0x54,0x20,&tmds,1);
   fprintf(o,"SCDC sink_ver=0x%02x tmds_config=0x%02x (want 0x03 for 4K60)\n", sink, tmds);
   fflush(o);
}

// DMUB bring-up (sequence from MECHREVO dmubboot.c start, generic DCN314). Assumes fw already loaded via PSP.
enum { CW3_O=0x2800000, CW4_O=0x2810000, CW5_O=0x2820000, CW6_O=0x2840000, FBHI=0x80 };
static int dmub_start(const char* vbios){
   FILE* f=fopen(vbios,"rb"); if(!f){perror(vbios);return 1;}
   static uint8_t vb[0x4200]; size_t n=fread(vb,1,sizeof vb,f); fclose(f);
   printf("start: vbios %zu bytes\n",n);
   for(uint32_t o=0;o<0x4200;o+=4){uint32_t v;memcpy(&v,vb+o,4);uc_vw(CW3_O+o,v);}
   for(uint32_t o=0;o<0x4000;o+=4) uc_vw(CW4_O+o,0);
   for(uint32_t o=0;o<0x11000;o+=4) uc_vw(CW5_O+o,0);
   for(uint32_t o=0;o<0xd000;o+=4) uc_vw(CW6_O+o,0);
   if(!(uc_rd(0x36c0)&1)){ uc_wr(0x36b8,0x80020000); for(int i=0;i<100&&(uc_rd(0x36b8)&0x80000000u);i++)usleep(1000); usleep(30000); }
   uc_wr(0x36c0, uc_rd(0x36c0)|1);
   uc_wr(0x36b6, uc_rd(0x36b6)&~0x10000u);
   uc_wr(0x3802, uc_rd(0x3802)|1);
   uc_wr(0x3697,0);uc_wr(0x3696,0);uc_wr(0x369b,0);uc_wr(0x369a,0);uc_wr(0x3699,0);uc_wr(0x3698,0);uc_wr(0x36a3,0);uc_wr(0x36b8,0);
   uc_wr(0x367b,CW3_O);uc_wr(0x367c,FBHI);uc_wr(0x3668,0x63000000);uc_wr(0x3670,0x83004200);
   uc_wr(0x367d,CW4_O);uc_wr(0x367e,FBHI);uc_wr(0x3669,0x64000000);uc_wr(0x3671,0x84004000);
   uc_wr(0x367f,CW5_O);uc_wr(0x3680,FBHI);uc_wr(0x366a,0x65000000);uc_wr(0x3672,0x85010040);
   uc_wr(0x3658,CW5_O);uc_wr(0x3659,FBHI);uc_wr(0x3662,0x8001003f);
   uc_wr(0x3681,CW6_O);uc_wr(0x3682,FBHI);uc_wr(0x366b,0x66000000);uc_wr(0x3673,0x8600cd00);
   uc_wr(0x3698,0xa0000010);uc_wr(0x3699,0x00010030);
   uc_wr(0x3694,0x64000000);uc_wr(0x3695,0x2000);
   uc_wr(0x369a,0x64002000);uc_wr(0x369b,0x2000);
   uc_wr(0x36b1,0x08000280);
   uc_wr(0x3802, uc_rd(0x3802)&~1u);
   uc_wr(0x36b2,0);
   uc_wr(0x36b6,(uc_rd(0x36b6)&~0x100000u)|0x10000u);
   uc_wr(0x36c0, uc_rd(0x36c0)&~1u);
   uint32_t s=0; for(int i=0;i<500;i++){s=uc_rd(0x36a3); if((s&3)==3)break; usleep(1000);}
   printf("boot SCRATCH0=0x%08x (%s)\n",s,(s&3)==3?"DAL fw running, mailbox ready":"NOT up");
   return (s&3)==3?0:2;
}

static void set_surface(uint64_t fb_mc,unsigned w,unsigned h){
   phxdcn314::Io io{cb_rd,cb_wr,cb_dly,nullptr};
   uc_wr(0x504a, uc_rd(0x504a)|1);                 // OTG0 master update lock
   uc_wr(0x3aaa,(h<<16)|w);                        // HUBP0 viewport
   uc_wr(0x3ac7,(w-1)&0x3fff);                     // HUBPREQ0 pitch (pixels-1)
   uc_wr(0x3acb,(uint32_t)(fb_mc>>32));            // primary addr high
   uc_wr(0x3aca,(uint32_t)fb_mc);                  // primary addr low (arms flip)
   uc_wr(0x504a, uc_rd(0x504a)&~1u);               // unlock
   printf("surface: %ux%u fb_mc 0x%llx\n",w,h,(unsigned long long)fb_mc);
}

static bool parse_mode(const char* s, phxtiming::Mode* m){
   unsigned w,h,hz; if(sscanf(s,"%ux%u@%u",&w,&h,&hz)!=3) return false;
   if(w==3840&&h==2160&&hz==60){ *m={594000,3840,176,88,4400,2160,8,10,2250,true,true}; return true; }
   if(w==2560&&h==1440&&hz==60){ *m={244800,2560,48,32,2720,1440,3,5,1500,true,true}; return true; }
   if(w==1920&&h==1080&&hz==60){ *m={148500,1920,88,44,2200,1080,4,5,1125,true,true}; return true; }
   fprintf(stderr,"unsupported mode %s (use 3840x2160@60 / 2560x1440@60 / 1920x1080@60)\n",s); return false;
}

static int do_modeset(const char* ms, uint64_t fb_mc){
   phxtiming::Mode m; if(!parse_mode(ms,&m)) return 1;
   phxdcn314::Io io{cb_rd,cb_wr,cb_dly,nullptr};
   phxdmubinbox::Io dio{cb_rd,cb_wr,cb_vr,cb_vw,cb_dly,nullptr};
   phxdmubinbox::Inbox ib{};
   auto st=phxdmubinbox::locate(dio,FB_MC_BASE,VRAM_SIZE,&ib);
   if(st!=phxdmubinbox::Status::Ok){ fprintf(stderr,"inbox locate: %s\n",phxdmubinbox::name(st)); return 2; }
   if(!phxdmubinbox::ready(dio)){ fprintf(stderr,"DMUB not running driver firmware (run start first)\n"); return 2; }
   printf("inbox vramOff 0x%llx cap 0x%x\n",(unsigned long long)ib.vramOff,ib.capacity);
   phxdcn314::ScdcIo scdc{scdc_read,scdc_write,nullptr};
   phxdcn314::DpmsCtx ctx(io,dio,&ib,phxdmubcmd::Signal::Hdmi,m.pixelKhz);
   ctx.scdc=&scdc;
   unsigned vic = (m.hActive==3840&&m.vActive==2160)?97:(m.hActive==1920&&m.vActive==1080)?16:0;
   ctx.avi=phxavi::avi(vic,2,m.hTotal,m.vTotal);
   set_surface(fb_mc,m.hActive,m.vActive);
   printf("modeset %ux%u@%u pix %u kHz...\n",m.hActive,m.vActive,m.refreshMilliHz()/1000,m.pixelKhz);
   auto r=phxdcn314::modeset(ctx,m,kDml60,phxdmubcmd::Signal::Hdmi);
   printf("result: timingOk=%d frontEnd=%d dmub=%s scdcOn(read=%d write=%d tmds=0x%x)\n",
      r.timingOk,(int)r.frontEnd,phxdmubinbox::name(ctx.dmub),ctx.scdcOn.readOk,ctx.scdcOn.writeOk,ctx.scdcTmdsAfterOn);
   return (r.timingOk&&r.frontEnd==phxdcn314::Result::Ok)?0:3;
}

// modeset + diagnostics + 10s auto-reboot watchdog (cancel with `phxmode confirm`)
static int do_test(const char* ms, uint64_t fb_mc){
   unlink("/tmp/phxmode.confirm");
   int rc = do_modeset(ms, fb_mc);
   diag(stdout);
   if(FILE* log=fopen("/Users/Shared/gpu/phxmode-test.log","a")){ fprintf(log,"== test %s ==\n",ms); diag(log); fclose(log); }
   pid_t p=fork();
   if(p==0){ setsid(); sleep(10); if(access("/tmp/phxmode.confirm",F_OK)!=0) system("/sbin/shutdown -r now"); _exit(0); }
   printf("WATCHDOG: auto-reboot in 10s unless you run 'phxmode confirm'. If the picture is good, confirm now.\n");
   return rc;
}

static int do_edid(void){
   uint8_t e[256]; uint32_t len=0;
   uint32_t r=phxi2c::readEdid(hw,e,&len);
   if(r){ fprintf(stderr,"EDID read: %s\n",phxi2c::resultName(r)); return 1; }
   printf("EDID %u bytes\n",len);
   phxtiming::Mode modes[16]; int n=phxtiming::modesFromEdid(e,len,modes,16);
   for(int i=0;i<n;i++) printf("  %ux%u@%u pix %u kHz\n",modes[i].hActive,modes[i].vActive,modes[i].refreshMilliHz()/1000,modes[i].pixelKhz);
   return 0;
}

int main(int argc,char**argv){
   if(argc<2){ fprintf(stderr,"usage: phxmode status|start <vbios>|edid|surface <fb_mc> <w> <h>|modeset <WxH@Hz> <fb_mc>\n"); return 1; }
   if(open_kext()) return 1;
   if(!strcmp(argv[1],"status")) status();
   else if(!strcmp(argv[1],"start")&&argc>=3) return dmub_start(argv[2]);
   else if(!strcmp(argv[1],"edid")) return do_edid();
   else if(!strcmp(argv[1],"surface")&&argc>=5) set_surface(strtoull(argv[2],NULL,16),atoi(argv[3]),atoi(argv[4]));
   else if(!strcmp(argv[1],"modeset")&&argc>=4) return do_modeset(argv[2],strtoull(argv[3],NULL,16));
   else if(!strcmp(argv[1],"test")&&argc>=4) return do_test(argv[2],strtoull(argv[3],NULL,16));
   else if(!strcmp(argv[1],"confirm")){ int fd=open("/tmp/phxmode.confirm",O_CREAT|O_WRONLY,0644); if(fd>=0)close(fd); printf("confirmed: watchdog cancelled\n"); }
   else if(!strcmp(argv[1],"diag")) diag(stdout);
   else { fprintf(stderr,"bad args\n"); return 1; }
   return 0;
}