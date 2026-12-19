#include <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
int main(void){
 CGDirectDisplayID d=CGMainDisplayID();
 CGDisplayModeRef cur=CGDisplayCopyDisplayMode(d);
 CFArrayRef modes=CGDisplayCopyAllDisplayModes(d,NULL);
 if(!cur||!modes)return 2;
 int flags=0;
 for(CFIndex i=0;i<CFArrayGetCount(modes);i++){
 CGDisplayModeRef m=(CGDisplayModeRef)CFArrayGetValueAtIndex(modes,i);
 double hz=CGDisplayModeGetRefreshRate(m);
 size_t w=CGDisplayModeGetWidth(m),h=CGDisplayModeGetHeight(m);
 printf("%s %zux%zu %.3f Hz  ID %d\n",CGDisplayModeGetIODisplayModeID(cur)==CGDisplayModeGetIODisplayModeID(m)?"*":" ",w,h,hz,CGDisplayModeGetIODisplayModeID(m));
 if(w==2560&&h==1440)flags|=hz>59&&hz<61?1:hz>119&&hz<121?2:hz>143&&hz<145?4:0;
 }
 CFRelease(modes); CGDisplayModeRelease(cur);return flags==7?0:1;
}
