#include "setup_applets.h"
#include <SDL.h>
#include <stdio.h>
#include <string.h>

bool setup_netconnect(const u8 *input, size_t input_size, u8 output[4]) {
    if (!output) return false;
    printf("[Applet] netconnect input:");
    for (size_t i = 0; input && i < input_size && i < 16; ++i) printf(" %02x", input[i]);
    printf(" (%zu bytes)\n", input_size);
    /* No networks exist in the emulator: answer "Set Up Later" (Starter maps
       1 to StBack and 2 to StNext without setting its connected flag). */
    memset(output, 0, 4);
    output[0] = 2;
    return true;
}
