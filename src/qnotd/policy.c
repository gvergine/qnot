/* SPDX-License-Identifier: Apache-2.0 */
#include "policy.h"

#include <secpol/secpol.h>

#include <string.h>

/* A file alone is no policy: the kernel must have it, see secpolpush. */
static bool g_active;

void policy_open(void)
{
    uint32_t id;

    /* If this fails there is no file, and the functions below find no name. */
    (void)secpol_open(NULL, SECPOL_USE_AS_DEFAULT);
    g_active = secpol_get_policy_id(&id) == 0 && id != SECPOL_POLICY_ID_NO_POLICY;
}

const char *policy_type_name(uint32_t id)
{
    return g_active ? secpol_get_type_name(NULL, id) : NULL;
}

bool policy_type_id(const char *name, uint32_t *id)
{
    if (!g_active)
        return false;
    *id = secpol_get_type_id(NULL, name);
    return *id != SECPOL_INVALID_TYPE;
}

bool policy_wants_types(void)
{
    const char *own = policy_type_name(secpol_type_id());

    return g_active && (!own || strcmp(own, "default") != 0);
}
