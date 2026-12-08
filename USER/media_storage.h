#ifndef MEDIA_STORAGE_H
#define MEDIA_STORAGE_H
#include "ff.h"
#include "FreeRTOS.h"
#include "semphr.h"

/* Audio and metadata share FatFs and the SDIO driver. Serialize each file call. */
static __inline FRESULT media_open(SemaphoreHandle_t lock, FIL *file, const TCHAR *path)
{
    FRESULT result;
    if (lock) xSemaphoreTake(lock, portMAX_DELAY);
    result = f_open(file, path, FA_READ);
    if (lock) xSemaphoreGive(lock);
    return result;
}

static __inline FRESULT media_read(SemaphoreHandle_t lock, FIL *file, void *data, UINT bytes, UINT *read)
{
    FRESULT result;
    if (lock) xSemaphoreTake(lock, portMAX_DELAY);
    result = f_read(file, data, bytes, read);
    if (lock) xSemaphoreGive(lock);
    return result;
}

static __inline FRESULT media_seek(SemaphoreHandle_t lock, FIL *file, DWORD offset)
{
    FRESULT result;
    if (lock) xSemaphoreTake(lock, portMAX_DELAY);
    result = f_lseek(file, offset);
    if (lock) xSemaphoreGive(lock);
    return result;
}

static __inline void media_close(SemaphoreHandle_t lock, FIL *file)
{
    if (lock) xSemaphoreTake(lock, portMAX_DELAY);
    f_close(file);
    if (lock) xSemaphoreGive(lock);
}
#endif
