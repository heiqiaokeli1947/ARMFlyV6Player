#ifndef PLAYER_H
#define PLAYER_H
#include "ff.h"
#include "sys.h"
#include "FreeRTOS.h"
#include "task.h"
void player_set_task(TaskHandle_t task);
int player_open(const TCHAR *path);
int player_open_at(const TCHAR *path, uint32_t milliseconds, int paused);
extern volatile uint32_t player_duration_ms;
extern volatile int player_finished;
extern char player_title[144], player_artist[144];
void player_stop(void);
void player_pump(void);
uint32_t player_milliseconds(void);
void player_eq(unsigned band, int db);
void player_bass_set(int enabled, unsigned strength);
void player_volume(unsigned level);
extern volatile unsigned player_period;
extern volatile unsigned player_rate, player_seconds, player_underruns;
extern volatile int player_active, player_paused, player_failed;
#endif
