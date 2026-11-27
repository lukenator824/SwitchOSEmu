#include "shared_font.h"
#include <stdlib.h>

bool shared_font_decode(const u8 *source, size_t source_size, u8 **font, size_t *font_size) {
    static const u8 mask[4] = {0x49, 0x62, 0x18, 0x06};
    static const u8 magic[4] = {0x7f, 0x9a, 0x02, 0x18};
    if (!source || !font || !font_size || source_size < 12 || source_size > 0x1100000 || (source_size & 3)) return false;
    for (size_t i=0; i<4; i++) if ((source[i] ^ mask[i]) != magic[i]) return false;
    u32 length=0;
    for (size_t i=4; i<8; i++) length=(length<<8) | (source[i] ^ mask[i&3]);
    if (length != source_size-8 || length < 4) return false;
    u8 *result=malloc(length);
    if (!result) return false;
    for (size_t i=0; i<length; i++) result[i]=source[i+8]^mask[i&3];
    if (!((result[0]==0 && result[1]==1 && result[2]==0 && result[3]==0) ||
          (result[0]=='O' && result[1]=='T' && result[2]=='T' && result[3]=='O'))) {
        free(result); return false;
    }
    *font=result; *font_size=length; return true;
}
