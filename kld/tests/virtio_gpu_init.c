
#include <linux/kernel.h>
#include <linux/pci.h>
#include <linux/err.h>
#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_connector.h>
#include <drm/drm_modes.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_crtc.h>

#include "kimpl/lx_kshim.h"
#include "drm/kdrm_client.h"

extern int kld_init_virtio(void);              // drivers/virtio/virtio.c
extern int kld_init_drm_drv(void);             // drivers/gpu/drm/drm_drv.c
extern int kld_init_virtio_pci_common(void);   // drivers/virtio/virtio_pci_common.c
extern int kld_init_virtgpu_drv(void);         // drivers/gpu/drm/virtio/virtgpu_drv.c
extern struct pci_dev *lx_pci_bound_dev(void);
extern int kdrm_uapi_start(struct drm_device *dev);
extern void lx_result(const char *s);

static int run(const char *name, int (*fn)(void))
{
    lx_log("[kld-virtio_gpu] init ");
    lx_log(name);
    lx_log(" -> ");
    int rc = fn ? fn() : -1;
    if (rc < 0) { lx_log("-"); lx_log_u((unsigned long)-rc); }
    else        { lx_log_u((unsigned long)rc); }
    lx_log("\n");
    return rc;
}

int kld_family_init(void)
{
    int rc;
    // the virtio bus first: virtio_gpu_driver registers on it, and virtio-pci's
    // probe creates the device it binds.
    rc = run("virtio", kld_init_virtio);
    if (rc)
        return rc;
    rc = run("drm core", kld_init_drm_drv);
    if (rc)
        return rc;
    rc = run("virtio-pci", kld_init_virtio_pci_common);
    if (rc)
        return rc;
    // last: its module_init registers the VIRTIO_ID_GPU driver, which the bus
    // then matches against the device virtio-pci just created, and its probe
    // runs virtio_gpu_probe -> KMS + GEM init.
    rc = run("virtio-gpu", kld_init_virtgpu_drv);
    return rc;
}

// This is the family's own report of what the driver actually created. A PASS needs a real registered
// drm device with at least one connector. The screendump comparison in the regression script then
// shows that the pixels reached the emulated host GPU. virtio_gpu_device keeps its negotiated feature
// flags and outputs[] in the driver's private struct.

static void vgpu_report(struct drm_device *dev, bool committed)
{
    struct drm_connector *conn;
    struct drm_connector_list_iter iter;
    int nconn = 0;
    int nmode = 0;
    char verdict[200];
    char *v = verdict;

    drm_connector_list_iter_begin(dev, &iter);
    while ((conn = drm_connector_list_iter_next(&iter))) {
        struct drm_display_mode *m;
        int cm = 0;
        list_for_each_entry(m, &conn->modes, head) cm++;
        nconn++;
        nmode += cm;
        lx_log("[kld-virtio_gpu] connector ");
        lx_log(conn->name);
        lx_log(" status=");
        lx_log_u((unsigned long)conn->status);
        lx_log(" modes=");
        lx_log_u((unsigned long)cm);
        lx_log("\n");
    }
    drm_connector_list_iter_end(&iter);

    lx_log("[kld-virtio_gpu] drm device registered, connectors=");
    lx_log_u((unsigned long)nconn);
    lx_log(" modes=");
    lx_log_u((unsigned long)nmode);
    lx_log("\n");

    {
        // a PASS here means the client committed a mode on a real connector. A registered
        // device with no probe (modes=0) only shows that the pci probe ran, which the log
        // already shows. It is not a drawing path.
        const char *pre = !committed      ? "FAIL modeset not committed"
                          : nconn == 0    ? "FAIL no connector"
                          : nmode == 0    ? "FAIL no mode"
                                          : "PASS";
        while (*pre) *v++ = *pre++;
    }
    {
        const char *t = " connectors=";
        while (*t) *v++ = *t++;
        char tmp[8]; int k = 0;
        if (nconn == 0) tmp[k++] = '0';
        else { for (unsigned x = (unsigned)nconn; x; x /= 10) tmp[k++] = (char)('0' + x % 10); }
        while (k) *v++ = tmp[--k];
    }
    {
        const char *t = " modes=";
        while (*t) *v++ = *t++;
        char tmp[8]; int k = 0;
        if (nmode == 0) tmp[k++] = '0';
        else { for (unsigned x = (unsigned)nmode; x; x /= 10) tmp[k++] = (char)('0' + x % 10); }
        while (k) *v++ = tmp[--k];
    }
    *v = 0;
    lx_result(verdict);
}

// after the probe bound a device: publish /dev/dri (only when the kernel flag
// is on) and drive the display client, exactly as the cirrus/bochs families do.
// The client commits a dumb framebuffer through virtio-gpu's KMS path; the
// regression script then screendumps the emulated device and compares every
// pixel, which is the proof that the whole drawing chain (resource create,
// transfer-to-host, resource flush) went to the emulated host GPU.
void kld_family_after_probe(void)
{
    // virtio-gpu binds on the VIRTIO bus, not as a pci driver. So pci_get_drvdata(bound
    // pci_dev) returns the private data of virtio-pci, not a drm_device. Resolve the drm
    // device the way a userspace open() does: acquire minor 0 from the drm minors xarray.
    // That also takes a reference on the device for us.
    extern struct xarray drm_minors_xa;
    struct drm_minor *minor = drm_minor_acquire(&drm_minors_xa, 0);
    struct drm_device *dev = IS_ERR(minor) ? NULL : minor->dev;
    if (!dev) {
        lx_result("FAIL no drm device registered on minor 0");
        return;
    }
    kdrm_uapi_start(dev);
    // the mode probe runs inside kdrm_client_setup, so the report comes after
    // it: before the probe a connector has no modes and its status is unknown,
    // and a PASS would rest on having registered a device, not on having drawn.
    int rc = kdrm_client_setup(dev);
    if (rc == 0) {
        if (kdrm_client_serve_enable() != 0)
            kdrm_client_test_pattern();
    }
    vgpu_report(dev, rc == 0);
    drm_minor_release(minor);
}

// end
