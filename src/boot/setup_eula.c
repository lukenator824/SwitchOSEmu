#include "setup_eula.h"
#include "romfs_reader.h"
#include <SDL.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const u8 *p; size_t n; } Span;

static u32 le32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u8 *decode_yaz0(Span src, size_t *length) {
    if (src.n < 16 || memcmp(src.p,"Yaz0",4)) return NULL;
    u32 size = (u32)src.p[4] << 24 | (u32)src.p[5] << 16 | (u32)src.p[6] << 8 | src.p[7];
    if (size < 32 || size > 4*1024*1024) return NULL;
    u8 *out = malloc(size);
    if (!out) return NULL;
    size_t at = 16, n = 0;
    while (n < size && at < src.n) {
        u8 control = src.p[at++];
        for (u32 mask = 0x80; mask && n < size; mask >>= 1) {
            if (control & mask) {
                if (at >= src.n) goto invalid;
                out[n++] = src.p[at++];
            } else {
                if (src.n-at < 2) goto invalid;
                u8 high = src.p[at++];
                size_t distance = ((high & 15) << 8) + src.p[at++] + 1;
                size_t count = (high >> 4) + 2;
                if (count == 2) {
                    if (at >= src.n) goto invalid;
                    count = 18 + src.p[at++];
                }
                if (distance > n || count > size-n) goto invalid;
                while (count--) { out[n] = out[n-distance]; n++; }
            }
        }
    }
    if (n != size) goto invalid;
    *length = size;
    return out;
invalid:
    free(out);
    return NULL;
}

/* MSBT's label buckets refer to strings by index in the TXT2 table. */
static char *message(Span labels, Span texts, const char *key) {
    if (labels.n < 4 || texts.n < 4) return NULL;
    u32 buckets = le32(labels.p), count = le32(texts.p);
    if (buckets > (labels.n-4)/8 || count > (texts.n-4)/4) return NULL;
    u32 hash = 0;
    for (const char *c = key; *c; c++) hash = hash * 0x492 + (u8)*c;
    if (!buckets) return NULL;
    const u8 *bucket = labels.p + 4 + 8*(hash%buckets);
    size_t at = le32(bucket+4);
    for (u32 i=0; i<le32(bucket) && at<labels.n; ++i) {
        size_t len = labels.p[at++];
        if (len+4 > labels.n-at) return NULL;
        u32 index = le32(labels.p+at+len);
        if (len == strlen(key) && !memcmp(labels.p+at,key,len) && index < count) {
            size_t start = le32(texts.p+4+4*index);
            size_t end = index+1 < count ? le32(texts.p+8+4*index) : texts.n;
            if (start >= end || end > texts.n || (end-start)%2 || end-start < 4 ||
                texts.p[end-1] || texts.p[end-2]) return NULL;
            return SDL_iconv_string("UTF-8","UTF-16LE",(const char *)texts.p+start,end-start);
        }
        at += len+4;
    }
    return NULL;
}

static bool document(Span image, bool hkt) {
    if (image.n < 32 || memcmp(image.p,"MsgStdBn",8) || image.p[8] != 0xff ||
        image.p[9] != 0xfe || image.p[12] != 1) return false;
    size_t at = 32;
    Span labels = {0}, texts = {0};
    unsigned sections = image.p[14] | (unsigned)image.p[15]<<8;
    for (unsigned i=0; i<sections; ++i) {
        if (at > image.n || image.n-at < 16) return false;
        size_t size = le32(image.p+at+4);
        if (size > image.n-at-16) return false;
        Span body = {image.p+at+16,size};
        if (!memcmp(image.p+at,"LBL1",4)) labels = body;
        if (!memcmp(image.p+at,"TXT2",4)) texts = body;
        at += 16 + ((size+15) & ~(size_t)15);
    }
    char *title = message(labels,texts,hkt ? "Eula_Header_HKT" : "Eula_Header");
    char *body = message(labels,texts,hkt ? "Eula_Content_HKT" : "Eula_Content");
    bool ok = title && *title && body && *body && setup_eula_present(title,body);
    SDL_free(title);
    SDL_free(body);
    return ok;
}

bool setup_eula_show(FILE *romfs, size_t size, u64 language, const u8 *arg, size_t arg_size) {
    if (!arg || arg_size != 12 || arg[0] != 3) return false;
    u32 region = le32(arg+8);
    if (region > 5) return false;
    char lang[3] = {(char)language,(char)(language>>8),0};
    char locale[8];
    switch (region) {
    case 0: strcpy(locale,"JPja"); break;
    case 1:
        snprintf(locale,sizeof(locale),"US%s", !strcmp(lang,"fr") || !strcmp(lang,"es") ||
                                              !strcmp(lang,"pt") ? lang : "en");
        break;
    case 2: case 3:
        snprintf(locale,sizeof(locale),"EU%s", !strcmp(lang,"de") || !strcmp(lang,"es") ||
                !strcmp(lang,"fr") || !strcmp(lang,"it") || !strcmp(lang,"nl") ||
                !strcmp(lang,"pt") || !strcmp(lang,"ru") ? lang : "en");
        break;
    case 4:
        strcpy(locale,!strcmp(lang,"ko") ? "KRko" : !strcmp(lang,"zh") ? "TWzh" : "EUen");
        break;
    default: strcpy(locale,"CNzhT"); break;
    }
    char path[40];
    snprintf(path,sizeof(path),"%s/Eula.msbt.szs",locale);
    u8 *compressed = NULL;
    size_t compressed_size = 0, decoded_size = 0;
    if (!setup_romfs_read(romfs,size,path,&compressed,&compressed_size)) return false;
    u8 *decoded = decode_yaz0((Span){compressed,compressed_size},&decoded_size);
    free(compressed);
    bool ok = decoded && document((Span){decoded,decoded_size},region==4);
    free(decoded);
    return ok;
}

#ifndef __APPLE__
/* SDL's portable text dialog has no scroll view. Keep each page small. */
bool setup_eula_present(const char *title, const char *text) {
    if (getenv("SWITCHOS_AUTOPILOT")) return true;
    const char *driver = SDL_GetCurrentVideoDriver();
    if (!driver || !strcmp(driver,"dummy") || !strcmp(driver,"offscreen")) return false;
    while (*text) {
        size_t n = strlen(text);
        if (n > 1200) {
            n = 1200;
            while (((u8)text[n] & 0xc0) == 0x80) n--;
            for (size_t i=n; i>n/2; i--)
                if (text[i-1] == ' ' || text[i-1] == '\n') { n=i; break; }
        }
        char page[1201];
        memcpy(page,text,n); page[n]=0;
        text += n;
        SDL_MessageBoxButtonData buttons[] = {
            {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT,0,"Close"},
            {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT,1,"Next"}
        };
        SDL_MessageBoxData box = {SDL_MESSAGEBOX_INFORMATION,SDL_GetKeyboardFocus(),title,
                                  page,*text ? 2 : 1,buttons,NULL};
        int choice = 0;
        if (SDL_ShowMessageBox(&box,&choice) < 0) return false;
        if (choice != 1) break;
    }
    return true;
}
#endif
