#include "media_ui.h"
#include "v6_board.h"
#include "player.h"

/* Host writes command last. The frame is held across all requested rows. */
enum { SHOT_BEGIN = 1, SHOT_ROWS = 2, SHOT_END = 3 };
enum { SHOT_IDLE, SHOT_OK, SHOT_ERROR };
#define SHOT_LINES 8
volatile uint32_t screen_debug[8];
uint16_t screen_pixels[800 * SHOT_LINES];
static int held;
static uint32_t activity;

void screen_debug_init(void)
{
    screen_debug[0] = 0x5343524e;
    screen_debug[5] = PLAYER_UI_WIDTH;
    screen_debug[6] = PLAYER_UI_HEIGHT;
    screen_debug[7] = SHOT_LINES;
}

int screen_debug_service(void)
{
    uint32_t cmd = screen_debug[1];
    uint32_t first, rows, x, y;
    if (held && xTaskGetTickCount() - activity > pdMS_TO_TICKS(5000)) held = 0;
    if (!cmd) return held;
    screen_debug[4] = SHOT_ERROR;
    if (cmd == SHOT_BEGIN && PLAYER_UI_WIDTH <= 800) {
        held = 1;
        screen_debug[4] = SHOT_OK;
    } else if (cmd == SHOT_ROWS && held) {
        first = screen_debug[2];
        rows = screen_debug[3];
        if (rows && rows <= SHOT_LINES && first < PLAYER_UI_HEIGHT &&
            rows <= PLAYER_UI_HEIGHT - first) {
            for (y = 0; y < rows; y++) {
                for (x = 0; x < PLAYER_UI_WIDTH; x++)
                    screen_pixels[y * PLAYER_UI_WIDTH + x] = v6_front_buffer()[(first + y) * PLAYER_UI_WIDTH + x].full;
                    }
            screen_debug[4] = SHOT_OK;
        }
    } else if (cmd == SHOT_END) {
        held = 0;
        screen_debug[4] = SHOT_OK;
    }
    activity = xTaskGetTickCount();
    __DMB();
    screen_debug[1] = 0;
    return held;
}
