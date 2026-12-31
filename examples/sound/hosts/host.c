/* A program that uses sound.calx, with a made-up sound device and a made-up disk. The device's sample
 * number n is n + 1, so every sample says which one it is, and 0 is silence. The disk is slow: it reads
 * what it was given to write only as the write ends, as a real one may. */
#include <stdio.h>
#include <string.h>

#include "sound.h"

#define SIZE 4096
#define CALL 480

static uint8_t *source, *sound;
static uint64_t next; /* the device's next sample */

/* The writes that were started and haven't ended. */
static struct {
    const float* from;
    uint64_t at, n;
} started[2];
static int count;

static void start_write(uint8_t* context, uint32_t save, uint64_t at, const float* samples, uint64_t n) {
    (void)context;
    (void)save;
    started[count].from = samples;
    started[count].at = at;
    started[count++].n = n;
}

/* The device calls with 480 samples at a time, and the other thread keeps up with it. */
static void play(uint64_t samples) {
    float call[CALL];
    for (uint64_t end = next + samples; next < end; next += CALL) {
        for (int i = 0; i < CALL; i++) call[i] = (float)(next + i + 1);
        sound_data(source, next, call, CALL);
        sound_turn(sound);
    }
}

/* The disk is done: the save is what's in the memory now. Each place has to have its own sample, or
 * silence if that one was left out. */
static int end_writes(uint32_t save, uint64_t first) {
    static float file[SIZE];
    uint64_t n = 0, silent = 0;
    int pieces = count;
    for (; count > 0; count--) {
        memcpy(file + started[count - 1].at, started[count - 1].from, started[count - 1].n * sizeof(float));
        n += started[count - 1].n;
    }
    for (uint64_t i = 0; i < n; i++) {
        if (file[i] == 0) {
            silent++;
        } else if ((uint64_t)file[i] != first + i + 1) {
            printf("save %u: sample %d is where %d should be\n", save, (int)file[i] - 1, (int)(first + i));
            return 1;
        }
    }
    printf("save %u: samples %d to %d in %d pieces, %d of them silent\n", save, (int)first, (int)(first + n - 1), pieces,
           (int)silent);
    return sound_written(sound, save);
}

int main(void) {
    int bad = 0;
    calx_init();
    if (sound_open(SIZE, 16, start_write, NULL, &source, &sound) != 0) return 2;
    play(6000);
    uint64_t first;
    uint32_t save = sound_save(sound, &first);
    if (save == 0) return 3;
    /* It takes the disk as long as another 2,000 samples do. */
    play(2000);
    bad |= end_writes(save, first);
    play(960);
    save = sound_save(sound, &first);
    if (save == 0) return 3;
    bad |= end_writes(save, first);
    printf("%d samples left out\n", (int)sound_missed(sound));
    sound_close(source, sound);
    return calx_shutdown() || bad;
}
