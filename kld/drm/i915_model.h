// i915 register model seam. See i915_model.c.
#ifndef KLD_I915_MODEL_H
#define KLD_I915_MODEL_H

// argv "model:<variant>" turns the model on before the driver loads.
void i915_model_enable(const char *variant);
int i915_model_on(void);
void i915_model_set_bar0(unsigned long va, unsigned long len);
// one summary line (write counts per block) to the log.
void i915_model_summary(const char *when);
// rig: make the copy engine's blits leave memory alone so the health check fails.
int i915_model_health_fail(void);

#endif
// end of file.
