/* cc -std=c99 -O2 -pthread tests/dd_disk_id_test.c -o dd_disk_id_test */
#include "../src/main/dd_disk_id.h"
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>

static struct dd_disk_id state;
static int ready;
static int done;

static void* reader(void* unused)
{
    char id[5];
    (void)unused;
    __atomic_store_n(&ready, 1, __ATOMIC_RELEASE);
    do {
        if (dd_disk_id_load(&state, id)) {
            assert(id[4] == 0);
            assert(!memcmp(id, "ABCD", 4) || !memcmp(id, "wxyz", 4) || !memcmp(id, "----", 4));
        }
    } while (!__atomic_load_n(&done, __ATOMIC_ACQUIRE));
    return NULL;
}

int main(void)
{
    char id[5];
    pthread_t thread;
    char* disk = malloc(4);
    assert(disk);
    assert(!dd_disk_id_load(&state, id));
    memcpy(disk, "ABCD", 4);
    dd_disk_id_store(&state, disk);
    memset(disk, 0, 4);
    free(disk);
    assert(dd_disk_id_load(&state, id) && !strcmp(id, "ABCD"));
    dd_disk_id_store(&state, "----");
    assert(dd_disk_id_load(&state, id) && !strcmp(id, "----"));
    dd_disk_id_store(&state, "\0\0\0\0");
    assert(dd_disk_id_load(&state, id) && !memcmp(id, "\0\0\0\0", 5));
    dd_disk_id_store(&state, NULL);
    assert(!dd_disk_id_load(&state, id));

    if (pthread_create(&thread, NULL, reader, NULL) != 0)
        return 1;
    while (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) {}
    for (unsigned i = 0; i < 1000000; ++i) {
        dd_disk_id_store(&state, "ABCD");
        dd_disk_id_store(&state, "----");
        dd_disk_id_store(&state, "wxyz");
    }
    dd_disk_id_store(&state, NULL);
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
    if (pthread_join(thread, NULL) != 0)
        return 1;
    assert(!dd_disk_id_load(&state, id));
    return 0;
}
