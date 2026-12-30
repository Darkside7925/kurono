// the copy engine fills a buffer and the cpu reads it back. /dev/dri is offered
// only after that and i915's own start request both pass.

#include <linux/kernel.h>
#include "i915_drv.h"
#include "i915_request.h"
#include "gt/intel_gt.h"
#include "gt/intel_reset.h"
#include "gt/intel_migrate.h"
#include "gem/i915_gem_internal.h"
#include "gem/i915_gem_object.h"

#include "kimpl/lx_kshim.h"

#define FILL 0x5a5a1234u

int i915_health_check(struct drm_i915_private *i915)
{
    struct intel_gt *gt = to_gt(i915);
    struct drm_i915_gem_object *obj;
    struct i915_request *rq = NULL;
    char line[128];
    u32 *va, bad = 0;
    int err;

    err = intel_gt_terminally_wedged(gt);
    if (err) {
        lx_log("[kld-i915] health: the gpu is wedged, no program will use it\n");
        return -EIO;
    }
    obj = i915_gem_object_create_internal(i915, SZ_256K);
    if (IS_ERR(obj))
        return PTR_ERR(obj);
    va = i915_gem_object_pin_map_unlocked(obj, I915_MAP_WC);
    if (IS_ERR(va)) {
        i915_gem_object_put(obj);
        return PTR_ERR(va);
    }
    memset(va, 0, SZ_256K);
    wmb();
    i915_gem_object_lock(obj, NULL);
    {
        struct i915_gem_ww_ctx ww;
        i915_gem_ww_ctx_init(&ww, true);
        err = intel_migrate_clear(&gt->migrate, &ww, NULL, obj->mm.pages->sgl,
                                  obj->pat_index, false, FILL, &rq);
        i915_gem_ww_ctx_fini(&ww);
    }
    i915_gem_object_unlock(obj);
    if (rq) {
        long left = i915_request_wait(rq, 0, 2 * HZ);
        if (left < 0 && !err)
            err = (int)left;
        if (!err)
            err = rq->fence.error;
        i915_request_put(rq);
    }
    if (!err)
        for (u32 i = 0; i < SZ_256K / 4; i++)
            bad += READ_ONCE(va[i]) != FILL;
    i915_gem_object_unpin_map(obj);
    i915_gem_object_put(obj);
    if (!err && bad)
        err = -EIO;
    snprintf(line, sizeof(line), "[kld-i915] health: copy engine filled 256 KiB, rc=%d wrong words=%u -> %s\n",
             err, bad, err ? "FAIL" : "PASS");
    lx_log(line);
    return err;
}

// end of file.
