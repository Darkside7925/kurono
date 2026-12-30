// data symbols the drm core references but never owns. a generated stub is a
// function, so reading it as data would read code bytes.

#include <linux/kernel.h>
#include <linux/device/bus.h>
#include <linux/moduleparam.h>
#include <linux/kstrtox.h>
#include <linux/mm.h>

// USER_PTR_MAX lives in lx_data.c: it is x86 uaccess machinery, not drm data, and
// every family that calls access_ok() needs it.
int oops_in_progress;
int overflowuid = 65534;

// arch/x86/mm/init_64.c: the mask for kernel pte attributes. it moved to
// lx_data.c, which every family compiles (the sound core's memalloc reads it
// too); a second copy here collided on the i915 link.

// module parameter ops the drm core references from its __param section.
// nothing parses module parameters in the container, but if the debugfs param
// files are ever read these do the real conversion. param_ops_ulong moved to
// lx_data.c for the same reason as the pte mask.
int lx_param_set_bool(const char *val, const struct kernel_param *kp)
{
    if (!val)
        val = "1";
    return kstrtobool(val, kp->arg);
}

int lx_param_get_bool(char *buffer, const struct kernel_param *kp)
{
    return scnprintf(buffer, PAGE_SIZE, "%c\n", *(bool *)kp->arg ? 'Y' : 'N');
}

const struct kernel_param_ops param_ops_bool = {
    .flags = KERNEL_PARAM_OPS_FL_NOARG,
    .set = lx_param_set_bool,
    .get = lx_param_get_bool,
};

// end of file.
