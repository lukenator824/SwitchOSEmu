#include "surface.h"
#include <string.h>
int main(void) {
    u8 src[512], dst[512];
    for (int y=0;y<8;y++) for (int x=0;x<16;x++) src[(y/2)*64+(y%2)*16+x]=(u8)(y*16+x);
    if (!surface_decode_rgba8(src,sizeof(src),4,8,64,true,0,dst,128)) return 1;
    for(int i=0;i<128;i++) if(dst[i]!=(u8)i) return 2;
    if (surface_decode_rgba8(src,8,4,8,64,true,0,dst,128)) return 3;
    if (surface_decode_rgba8(src,sizeof(src),4,8,8,false,0,dst,128)) return 4;
    return 0;
}
