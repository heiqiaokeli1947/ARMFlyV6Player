#ifndef PLAYER_CLOCK_H
#define PLAYER_CLOCK_H

#ifndef PLAYER_SYSCLK_MHZ
#define PLAYER_SYSCLK_MHZ 168
#endif
#if PLAYER_SYSCLK_MHZ != 168 && PLAYER_SYSCLK_MHZ != 192 && PLAYER_SYSCLK_MHZ != 240
#error Unsupported player clock profile
#endif
#define PLAYER_SYSCLK_HZ (PLAYER_SYSCLK_MHZ * 1000000UL)

/* Preserve or increase the real-time duration of a field encoded as cycles - 1. */
#define PLAYER_FSMC_FIELD(value) ((((value) + 1) * PLAYER_SYSCLK_MHZ + 167) / 168 - 1)

#define PLAYER_FSMC_ADDR_FIELD(value) \
    (PLAYER_FSMC_FIELD(value) > 15 ? 15 : PLAYER_FSMC_FIELD(value))

#endif
