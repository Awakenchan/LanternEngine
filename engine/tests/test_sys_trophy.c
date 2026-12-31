// SPDX-License-Identifier: GPL-3.0-or-later
#include "sys/sys.h"
#include <stdio.h>
#include <string.h>

static int failures;
#define EXPECT(condition) do { if (!(condition)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); ++failures; } } while (0)

/* The engine's hook (gpu/bbgpu.h): the runtime records the unlock and shows the trophy. */
static int hooks, hooked_id;
static char hooked_role[32];
void bbgpu_trophy_unlocked(int trophy, const char *role) {
    ++hooks;
    hooked_id = trophy;
    snprintf(hooked_role, sizeof hooked_role, "%s", role ? role : "(null)");
}

static void *fn(const char *name) {
    const SysLibrary *trophy = &sys_np_trophy;
    for (size_t i = 0; i < trophy->count; ++i)
        if (!strcmp(trophy->exports[i].name, name)) return trophy->exports[i].function;
    printf("FAIL missing %s\n", name);
    ++failures;
    return NULL;
}

int main(void) {
    int32_t (SYS_ABI *unlock)(int32_t, int32_t, int32_t, int32_t *) = fn("sceNpTrophyUnlockTrophy");
    if (failures) return 1;

    int32_t platinum = 0;
    sys_trophy_role("own");
    EXPECT(unlock(1, 2, 29, &platinum) == 0);
    EXPECT(platinum == -1);
    EXPECT(hooks == 1 && hooked_id == 29 && !strcmp(hooked_role, "own"));

    sys_trophy_role("guest");
    EXPECT(unlock(1, 2, 14, NULL) == 0);
    EXPECT(hooks == 2 && hooked_id == 14 && !strcmp(hooked_role, "guest"));

    sys_trophy_role(NULL);
    EXPECT(unlock(1, 2, 0, &platinum) == 0);
    EXPECT(hooks == 3 && hooked_id == 0 && !strcmp(hooked_role, "own") && platinum == -1);

    printf("%s\n", failures ? "sys trophy: FAILED" : "sys trophy: ok");
    return failures != 0;
}
