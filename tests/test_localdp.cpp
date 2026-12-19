#include <cstdint>
#include <cassert>
#include <cstdio>
uint64_t t;
uint32_t regs[0x5800];
bool stuck;
void IODelay(unsigned){}
uint64_t mach_absolute_time(){return t;}
void absolutetime_to_nanoseconds(uint64_t a,uint64_t *b){*b=a;}
void IOSleep(unsigned ms){
 t+=ms*1000000ull;
 if(ms==180 && !stuck){
  auto pixels=(regs[0x4fea]+1)*(regs[0x4fef]+1);
  regs[0x500c]+=uint64_t(regs[0x141])*ms/(pixels*1000ull);
 }
}
#include "localdp.h"
int main(){
 LocalDP::Pipe hw{regs};
 regs[DP0_CONFIG+256]=3;
 regs[REG_DPDTO0_MODULO]=600000000;
 regs[REG_OTG0_FRAME_COUNT]=0xfffffe;
 // Emulate stream status following enable on MMIO write.
 regs[0x56d1]=0x8000; regs[0x56d2]=0x855a; regs[0x56cb]=3;
 regs[0x56cc]=0x10201; regs[0x142]=0x23c34600; regs[0x141]=0x21893480;
 regs[0x4fea]=0xa4f; regs[0x4fef]=0x5c7; regs[0x570f]=0x0a0005a0;
 assert(hw.matches(0));assert(!hw.matches(1));assert(!hw.matches(2));
 regs[0x56d2]=0x8500;assert(!hw.matches(0));
 puts("Live HBR2 readback accepted, out-of-range M rejected");
 int hz[]={144,60,120};
 for(int a=0;a<3;a++)for(int b=0;b<3;b++){
  assert(hw.program(a));assert(hw.program(b));assert(hw.matches(b));
  assert((LocalDP::timings[b].refreshMilliHz()+500)/1000==unsigned(hz[b]));
  printf("%d -> %d OK\n",hz[a],hz[b]);
 }
 regs[DP0_CONFIG+256]=1;assert(!hw.matches(2));
 regs[DP0_CONFIG+256]=3;stuck=true;assert(!hw.program(1));
 stuck=false;assert(hw.program(2));assert(hw.matches(2));
 puts("lane rejection, stalled counter and return to 120 passed");
}
