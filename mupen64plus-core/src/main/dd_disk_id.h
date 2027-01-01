#ifndef M64P_DD_DISK_ID_H
#define M64P_DD_DISK_ID_H

#include <stdint.h>
#include <string.h>

/* The emulation thread owns disk storage. Publish the four bytes together
 * with a presence bit so a reader needs neither the disk nor its lifetime.
 * NULL means no drive. An empty drive publishes "----". */
struct dd_disk_id {
    uint64_t value;
};

static inline void dd_disk_id_store(struct dd_disk_id* state, const void* bytes)
{
    uint64_t value = 0;
    if (bytes != NULL) {
        uint32_t id;
        memcpy(&id, bytes, sizeof(id));
        value = (UINT64_C(1) << 32) | id;
    }
    __atomic_store_n(&state->value, value, __ATOMIC_RELEASE);
}

static inline int dd_disk_id_load(const struct dd_disk_id* state, char* out)
{
    uint64_t value = __atomic_load_n(&state->value, __ATOMIC_ACQUIRE);
    uint32_t id = (uint32_t)value;
    if (!value) return 0;
    memcpy(out, &id, sizeof(id));
    out[4] = '\0';
    return 1;
}

#endif
