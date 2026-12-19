// Diagnostic only. The first read deliberately samples at scheduling, before completion.
// Only stale pixels *after completion* fail this probe. Use a single private test surface.
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <Foundation/Foundation.h>
#include <time.h>
@protocol SubmitCheck
-(BOOL)commitAndWaitUntilSubmitted;
@end
static const int w=2560,h=1440;
static uint64_t tick(void){return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);}
static int inspect(IOSurfaceRef s, unsigned target,int *rows){
  volatile unsigned *base=IOSurfaceGetBaseAddress(s);
  size_t pitch=IOSurfaceGetBytesPerRow(s)/4;
  int bad=0; *rows=0;
  for(int y=0;y<h;y++){
    int n=0;
    for(int x=0;x<w;x+=16)n+=base[y*pitch+x]!=target;
    bad+=n; *rows+=(n>0&&n<w/16);
  }
  return bad;
}
int main(int argc,char **argv){@autoreleasepool{
 id<MTLDevice>d=MTLCreateSystemDefaultDevice();
 id<MTLCommandQueue> q=[d newCommandQueue];
 IOSurfaceRef s=IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth:@(w),(id)kIOSurfaceHeight:@(h),(id)kIOSurfaceBytesPerElement:@4,(id)kIOSurfaceBytesPerRow:@(4*w),(id)kIOSurfacePixelFormat:@(0x42475241)});
 if(!s||!q)return 2;
 MTLTextureDescriptor *td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
 td.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead;
 td.storageMode=MTLStorageModeShared;
 id<MTLTexture>tx=[d newTextureWithDescriptor:td iosurface:s plane:0];
 if(!tx){CFRelease(s);return 2;}
 printf("device=%s after=%s\n",d.name.UTF8String,getenv("NVMTL_SCHEDULE_AFTER_SURFACE_WRITES") ?: "default");
 int early=0,mixed=0,late=0;uint64_t ns=0;
 for(int i=0;i<125;i++)@autoreleasepool{
  id<MTLCommandBuffer>cb=[q commandBuffer];
  MTLRenderPassDescriptor *rp=[MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture=tx;
  rp.colorAttachments[0].loadAction=MTLLoadActionClear;
  rp.colorAttachments[0].storeAction=MTLStoreActionStore;
  rp.colorAttachments[0].clearColor=MTLClearColorMake(i%2,0,1-i%2,1);
  id<MTLRenderCommandEncoder>e=[cb renderCommandEncoderWithDescriptor:rp];if(!e)return 3;
  [e endEncoding];
  uint64_t begin=tick();
  if(argc>1 && [cb respondsToSelector:@selector(commitAndWaitUntilSubmitted)]){
   [(id)cb commitAndWaitUntilSubmitted];
  }else { if(argc>1)return 6; [cb commit]; [cb waitUntilScheduled]; }
  uint64_t t=tick();
  unsigned target=i%2?0xffff0000:0xff0000ff;
  int r1,r2;
  int err=inspect(s,target,&r1);
  [cb waitUntilCompleted];
  if(cb.status!=MTLCommandBufferStatusCompleted){NSLog(@"%@",cb.error);return 4;}
  int err2=inspect(s,target,&r2);
  if(i>=5){early+=err!=0;mixed+=r1!=0;late+=err2!=0;ns+=t-begin;}
 }
 printf("frames=120 scheduled_stale=%d mixed_rows_frames=%d completed_stale=%d scheduled_avg_us=%.1f\n",early,mixed,late,ns/120000.);
 CFRelease(s);return late?5:0;
}}
