/* Input-method registry (include/inputmethod.h). English passes every key through. */
#include "c3os.h"
#include "inputmethod.h"
#include "settings.h"

#define IM_MAX 8
#define IM_SETTING "input.method"

static const struct input_method english = { "en", "EN", "English (US)", NULL, NULL };
static const struct input_method *methods[IM_MAX] = { &english };
static int nmethods = 1;
static const struct input_method *current = &english;
static uint32_t seen;               /* settings version at which `current` was looked up */

int im_register(const struct input_method *m)
{
    if (!m || !m->id || nmethods >= IM_MAX) return -1;
    methods[nmethods++] = m;
    seen = 0;
    return 0;
}

int im_count(void) { return nmethods; }
const struct input_method *im_get(int i) { return i >= 0 && i < nmethods ? methods[i] : NULL; }

const struct input_method *im_current(void)
{
    uint32_t v = settings_version();
    if (v != seen) {                                /* the setting may have been changed by any app */
        seen = v;
        char id[16];
        const struct input_method *m = &english;
        if (setting_get_str(IM_SETTING, id, sizeof(id)) > 0)
            for (int i = 0; i < nmethods; i++) if (!strcmp(methods[i]->id, id)) m = methods[i];
        if (m != current) {
            if (current->reset) current->reset();
            current = m;
        }
    }
    return current;
}

int im_select(const char *id)
{
    for (int i = 0; i < nmethods; i++)
        if (!strcmp(methods[i]->id, id)) return setting_set_str(IM_SETTING, id);
    return -1;
}

void im_reset(void)
{
    const struct input_method *m = im_current();
    if (m->reset) m->reset();
}

bool im_filter(const struct im_key *in, struct im_result *out)
{
    const struct input_method *m = im_current();
    if (!m->key) return false;
    memset(out, 0, sizeof(*out));
    return m->key(in, out);
}
