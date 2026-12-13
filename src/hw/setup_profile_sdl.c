#include <stdlib.h>
#include "setup_profile.h"
#include <SDL.h>
#include <stdio.h>
#include <string.h>

/* SDL2 has no text-entry dialog. Keep the existing guest frame on screen and
   display the current edit in the window title while SDL collects UTF-8 input. */
bool setup_profile_create(SetupProfiles *profiles, u8 uid_out[16]) {
    if (getenv("SWITCHOS_AUTOPILOT") && profiles->count < SETUP_MAX_PROFILES)
        return setup_profile_add(profiles, "Player", 0, setup_icons[0].jpeg, setup_icons[0].size, uid_out);
    SDL_Window *window = SDL_GetKeyboardFocus();
    if (!window || profiles->count >= SETUP_MAX_PROFILES) return false;
    char *previous_title = SDL_strdup(SDL_GetWindowTitle(window));
    if (!previous_title) return false;
    char nickname[32] = {0};
    unsigned characters = 0;
    bool confirmed = false;
    SDL_StartTextInput();
    for (;;) {
        char title[180];
        snprintf(title, sizeof(title), "Create a local user — Nickname: %s (Enter to continue, Esc to go back)", nickname);
        SDL_SetWindowTitle(window, title);
        SDL_Event event;
        if (!SDL_WaitEvent(&event)) break;
        if (event.type == SDL_QUIT) { SDL_PushEvent(&event); break; }
        if (event.type == SDL_TEXTINPUT) {
            size_t used = strlen(nickname), len = strlen(event.text.text);
            unsigned added = 0;
            for (size_t i=0; i<len; i++) if (((unsigned char)event.text.text[i]&0xc0) != 0x80) added++;
            if (used+len < sizeof(nickname) && characters+added <= 10) {
                memcpy(nickname+used, event.text.text, len+1);
                characters += added;
            }
        } else if (event.type == SDL_KEYDOWN) {
            SDL_Keycode key = event.key.keysym.sym;
            if (key == SDLK_ESCAPE) break;
            if ((key == SDLK_RETURN || key == SDLK_KP_ENTER) && characters) { confirmed = true; break; }
            if (key == SDLK_BACKSPACE && characters) {
                size_t i = strlen(nickname)-1;
                while (i && ((unsigned char)nickname[i]&0xc0) == 0x80) i--;
                nickname[i] = 0;
                characters--;
            }
        }
    }
    SDL_StopTextInput();
    SDL_SetWindowTitle(window, previous_title);
    SDL_free(previous_title);
    if (!confirmed) return false;
    const SDL_MessageBoxButtonData buttons[] = {
        {SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT,-1,"Back"},
        {0,0,"Star"}, {0,1,"Heart"}, {0,2,"Sun"}
    };
    SDL_MessageBoxData dialog = {SDL_MESSAGEBOX_INFORMATION, window, "Create a local user",
        "Choose an icon to create this user.", 4, buttons, NULL};
    int avatar = -1;
    if (SDL_ShowMessageBox(&dialog,&avatar) < 0 || avatar < 0 || avatar > 2) return false;
    const SetupProfileIcon *icon = &setup_icons[avatar];
    return setup_profile_add(profiles, nickname, (unsigned)avatar, icon->jpeg, icon->size, uid_out);
}
