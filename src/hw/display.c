#include "display.h"
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>

static SDL_Window   *s_window;
static SDL_Renderer *s_renderer;
static SDL_Texture  *s_texture;
static int s_width, s_height;
static bool s_attached, s_controller_configured;
static u64 s_held_buttons, s_pressed_buttons;

u64 display_controller_input(bool *attached) {
    if (!s_controller_configured) {
        const char *initial = getenv("SWITCHOS_ATTACH_JOYCONS");
        s_attached = initial && initial[0] == '1' && !initial[1];
        s_controller_configured = true;
    }
    *attached = s_attached;
    u64 buttons = s_held_buttons | s_pressed_buttons;
    s_pressed_buttons = 0;
    /* Debug: pulse D-pad Down/Up to force controller-navigation focus so the
       selection cursor is exercised without a human at the keyboard. */
    if (getenv("SWITCHOS_AUTO_NAV")) {
        /* Hold D-pad Down in bursts: ~20 polls held, ~40 released, repeating,
           so the applet registers discrete navigation steps down the list. */
        static unsigned t;
        if ((t++ % 60) < 20) buttons |= (1ULL << 15);
    }
    return buttons;
}

int display_init(int width, int height, const char *title) {
    if (SDL_Init(SDL_INIT_VIDEO) < 0) {
        printf("[DISPLAY] SDL init failed: %s\n", SDL_GetError());
        return -1;
    }

    s_width = width;
    s_height = height;

    s_window = SDL_CreateWindow(title,
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width, height, SDL_WINDOW_SHOWN | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!s_window) {
        printf("[DISPLAY] Window creation failed: %s\n", SDL_GetError());
        return -1;
    }

    s_renderer = SDL_CreateRenderer(s_window, -1,
        SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!s_renderer) {
        printf("[DISPLAY] Renderer creation failed: %s\n", SDL_GetError());
        return -1;
    }

    s_texture = SDL_CreateTexture(s_renderer,
        SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING,
        width, height);
    if (!s_texture) {
        printf("[DISPLAY] Texture creation failed: %s\n", SDL_GetError());
        return -1;
    }

    SDL_SetRenderDrawColor(s_renderer, 0, 0, 0, 255);
    SDL_RenderClear(s_renderer);
    SDL_RenderPresent(s_renderer);

    printf("[DISPLAY] Initialized %dx%d\n", width, height);
    return 0;
}

void display_update(const u8 *framebuffer, int width, int height) {
    if (!framebuffer) return;
    static bool captured;
    static unsigned long frame_number;
    ++frame_number;
    if (getenv("SWITCHOS_FPS")) {
        static Uint32 fps_base; static unsigned fps_count;
        Uint32 now = SDL_GetTicks();
        if (!fps_base) fps_base = now;
        if (++fps_count, now - fps_base >= 1000) {
            fprintf(stderr, "[FPS] %.1f\n", fps_count * 1000.0 / (now - fps_base));
            fps_base = now; fps_count = 0;
        }
    }
    const char *capture = getenv("SWITCHOS_CAPTURE_FRAME");
    const char *capture_at = capture ? getenv("SWITCHOS_CAPTURE_FRAME_AT") : NULL;
    unsigned long at = capture_at ? strtoul(capture_at,NULL,10) : 0;
    /* Capture once at the requested frame, then re-save every 60 frames
       (overwriting) so the file always holds a recent frame for inspection. */
    bool due = capture && *capture && frame_number >= at &&
               (!captured || frame_number % 60 == 0);
    if (due) {
        SDL_Surface *surface = SDL_CreateRGBSurfaceWithFormatFrom(
            (void *)framebuffer,width,height,32,width*4,SDL_PIXELFORMAT_RGBA32);
        if (surface && SDL_SaveBMP(surface,capture) == 0) {
            captured = true;
            printf("[DISPLAY] Captured %dx%d frame to %s\n",width,height,capture);
        } else {
            fprintf(stderr,"[DISPLAY] Could not capture frame: %s\n",SDL_GetError());
        }
        SDL_FreeSurface(surface);
    }
    if (!s_texture) return;
    SDL_UpdateTexture(s_texture, NULL, framebuffer, width * 4);
    SDL_RenderClear(s_renderer);
    SDL_RenderCopy(s_renderer, s_texture, NULL, NULL);
    SDL_RenderPresent(s_renderer);
}

bool display_poll_events(void) {
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        if (e.type == SDL_QUIT)
            return false;
        if (e.type == SDL_KEYDOWN && e.key.keysym.sym == SDLK_ESCAPE)
            return false;
        if (e.type == SDL_WINDOWEVENT && e.window.event == SDL_WINDOWEVENT_FOCUS_LOST)
            s_held_buttons = s_pressed_buttons = 0;
        if ((e.type != SDL_KEYDOWN && e.type != SDL_KEYUP) || e.key.repeat) continue;
        u64 button;
        switch (e.key.keysym.sym) {
            case SDLK_F1: {
                if (e.type == SDL_KEYDOWN) {
                    if (!s_controller_configured) {
                        bool attached;
                        display_controller_input(&attached);
                    }
                    s_attached = !s_attached;
                    s_held_buttons = s_pressed_buttons = 0;
                    printf("[INPUT] Virtual Joy-Con pair %s\n",s_attached ? "attached" : "detached");
                }
                continue;
            }
            case SDLK_RETURN: button = 1ULL << 0; break;
            case SDLK_BACKSPACE: button = 1ULL << 1; break;
            case SDLK_x: button = 1ULL << 2; break;
            case SDLK_y: button = 1ULL << 3; break;
            case SDLK_LEFT: button = 1ULL << 12; break;
            case SDLK_UP: button = 1ULL << 13; break;
            case SDLK_RIGHT: button = 1ULL << 14; break;
            case SDLK_DOWN: button = 1ULL << 15; break;
            default: continue;
        }
        if (e.type == SDL_KEYDOWN) {
            s_held_buttons |= button;
            s_pressed_buttons |= button;
        } else {
            s_held_buttons &= ~button;
        }
    }
    return true;
}

void display_shutdown(void) {
    if (s_texture)  SDL_DestroyTexture(s_texture);
    if (s_renderer) SDL_DestroyRenderer(s_renderer);
    if (s_window)   SDL_DestroyWindow(s_window);
    SDL_Quit();
    printf("[DISPLAY] Shutdown\n");
}
