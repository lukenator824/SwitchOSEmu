#include "shared_font.h"
#include <stdlib.h>
#include <string.h>
int main(void) {
    const u8 plain[]={0x7f,0x9a,0x02,0x18,0,0,0,4,0,1,0,0};
    const u8 key[]={0x49,0x62,0x18,0x06}; u8 data[sizeof(plain)];
    for (unsigned i=0;i<sizeof(data);i++) data[i]=plain[i]^key[i%4];
    u8 *font=NULL; size_t size=0;
    if (!shared_font_decode(data,sizeof(data),&font,&size) || size!=4 || memcmp(font,plain+8,4)) return 1;
    free(font); data[7]^=1;
    if (shared_font_decode(data,sizeof(data),&font,&size)) return 2;
    if (shared_font_decode(data,8,&font,&size)) return 3;
    return 0;
}
