#!/usr/bin/env python3
# qemu_patch.py SRC : what the test system needs from QEMU 10.0.13 (nvme vmstate, a bigger keyboard queue).
import sys
p = sys.argv[1] + '/hw/nvme/ctrl.c'
s = open(p).read()
old = '''static const VMStateDescription nvme_vmstate = {
    .name = "nvme",
    .unmigratable = 1,
};
'''
new = r'''/*
 * Freeze and restore of a quiet controller on the same host, for the Kurono test rig.
 * Saved: PCI config, MSI-X, registers, queues, features, shadow doorbells, waiting AERs.
 * Refused: a command still in flight, CMB, PMR, SR-IOV.
 */
#define NVME_FAST_QS 65

typedef struct NvmeFastQ {
    uint8_t sq_on, cq_on, phase;
    uint16_t cqid, irq_enabled;
    uint32_t sq_head, sq_tail, sq_size;
    uint32_t cq_head, cq_tail, cq_size, vector;
    uint64_t sq_dma, cq_dma;
} NvmeFastQ;

static NvmeFastQ nvme_fast_q[NVME_FAST_QS];
static uint16_t nvme_fast_aer_cid[NVME_FAST_QS];

static bool nvme_fast_is_aer(NvmeCtrl *n, NvmeRequest *req)
{
    for (int i = 0; i < n->outstanding_aers; i++) {
        if (n->aer_reqs[i] == req) {
            return true;
        }
    }
    return false;
}

static int nvme_fast_pre_save(void *opaque)
{
    NvmeCtrl *n = opaque;
    int nq = n->params.max_ioqpairs + 1;

    if (nq > NVME_FAST_QS || n->params.cmb_size_mb || n->pmr.dev ||
        n->params.sriov_max_vfs || n->outstanding_aers > NVME_FAST_QS) {
        error_report("nvme: this configuration cannot be frozen");
        return -EINVAL;
    }
    memset(nvme_fast_q, 0, sizeof(nvme_fast_q));
    for (int i = 0; i < nq; i++) {
        NvmeCQueue *cq = n->cq[i];
        if (cq && !QTAILQ_EMPTY(&cq->req_list)) {
            nvme_post_cqes(cq);
            if (!QTAILQ_EMPTY(&cq->req_list)) {
                error_report("nvme: completions waiting on cq %d", i);
                return -EBUSY;
            }
        }
    }
    for (int i = 0; i < nq; i++) {
        NvmeSQueue *sq = n->sq[i];
        NvmeCQueue *cq = n->cq[i];
        NvmeFastQ *q = &nvme_fast_q[i];
        NvmeRequest *req;

        if (sq) {
            QTAILQ_FOREACH(req, &sq->out_req_list, entry) {
                if (!nvme_fast_is_aer(n, req)) {
                    error_report("nvme: a command is in flight on sq %d", i);
                    return -EBUSY;
                }
            }
            q->sq_on = 1;
            q->cqid = sq->cqid;
            q->sq_head = sq->head;
            q->sq_tail = sq->tail;
            q->sq_size = sq->size;
            q->sq_dma = sq->dma_addr;
        }
        if (cq) {
            q->cq_on = 1;
            q->phase = cq->phase;
            q->irq_enabled = cq->irq_enabled;
            q->cq_head = cq->head;
            q->cq_tail = cq->tail;
            q->cq_size = cq->size;
            q->vector = cq->vector;
            q->cq_dma = cq->dma_addr;
        }
    }
    memset(nvme_fast_aer_cid, 0, sizeof(nvme_fast_aer_cid));
    for (int i = 0; i < n->outstanding_aers; i++) {
        nvme_fast_aer_cid[i] = n->aer_reqs[i]->cqe.cid;
    }
    return 0;
}

static int nvme_fast_post_load(void *opaque, int version_id)
{
    NvmeCtrl *n = opaque;
    int nq = n->params.max_ioqpairs + 1;
    int pending = n->cq_pending;

    if (!nvme_fast_q[0].cq_on) {
        return 0;
    }
    for (int i = 0; i < nq; i++) {
        NvmeFastQ *q = &nvme_fast_q[i];
        NvmeCQueue *cq;

        if (!q->cq_on) {
            continue;
        }
        cq = i ? g_new0(NvmeCQueue, 1) : &n->admin_cq;
        nvme_init_cq(cq, n, q->cq_dma, i, q->vector, q->cq_size, q->irq_enabled);
        cq->head = q->cq_head;
        cq->tail = q->cq_tail;
        cq->phase = q->phase;
    }
    for (int i = 0; i < nq; i++) {
        NvmeFastQ *q = &nvme_fast_q[i];
        NvmeSQueue *sq;

        if (!q->sq_on) {
            continue;
        }
        if (!n->cq[q->cqid]) {
            return -EINVAL;
        }
        sq = i ? g_new0(NvmeSQueue, 1) : &n->admin_sq;
        nvme_init_sq(sq, n, q->sq_dma, i, q->cqid, q->sq_size);
        sq->head = q->sq_head;
        sq->tail = q->sq_tail;
    }
    for (int i = 0; i < n->outstanding_aers; i++) {
        NvmeRequest *req = QTAILQ_FIRST(&n->admin_sq.req_list);
        QTAILQ_REMOVE(&n->admin_sq.req_list, req, entry);
        QTAILQ_INSERT_TAIL(&n->admin_sq.out_req_list, req, entry);
        memset(&req->cqe, 0, sizeof(req->cqe));
        req->cqe.cid = nvme_fast_aer_cid[i];
        n->aer_reqs[i] = req;
    }
    for (int i = 1; i <= NVME_MAX_NAMESPACES; i++) {
        NvmeNamespace *ns = nvme_subsys_ns(n->subsys, i);

        if (!ns || (!ns->params.shared && ns->ctrl != n)) {
            continue;
        }
        if (nvme_csi_supported(n, ns->csi) && !ns->params.detached) {
            if (!ns->attached || ns->params.shared) {
                nvme_attach_ns(n, ns);
            }
        }
    }
    nvme_update_dsm_limits(n, NULL);
    n->cq_pending = pending;
    for (int i = 0; i < nq; i++) {
        if (n->sq[i] && n->sq[i]->head != n->sq[i]->tail) {
            qemu_bh_schedule(n->sq[i]->bh);
        }
    }
    return 0;
}

static const VMStateDescription nvme_fast_q_vmstate = {
    .name = "nvme/q",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(sq_on, NvmeFastQ),
        VMSTATE_UINT8(cq_on, NvmeFastQ),
        VMSTATE_UINT8(phase, NvmeFastQ),
        VMSTATE_UINT16(cqid, NvmeFastQ),
        VMSTATE_UINT16(irq_enabled, NvmeFastQ),
        VMSTATE_UINT32(sq_head, NvmeFastQ),
        VMSTATE_UINT32(sq_tail, NvmeFastQ),
        VMSTATE_UINT32(sq_size, NvmeFastQ),
        VMSTATE_UINT32(cq_head, NvmeFastQ),
        VMSTATE_UINT32(cq_tail, NvmeFastQ),
        VMSTATE_UINT32(cq_size, NvmeFastQ),
        VMSTATE_UINT32(vector, NvmeFastQ),
        VMSTATE_UINT64(sq_dma, NvmeFastQ),
        VMSTATE_UINT64(cq_dma, NvmeFastQ),
        VMSTATE_END_OF_LIST()
    }
};

static int nvme_fast_get_globals(QEMUFile *f, void *pv, size_t size,
                                 const VMStateField *field)
{
    int ret = 0;
    for (int i = 0; i < NVME_FAST_QS && !ret; i++) {
        ret = vmstate_load_state(f, &nvme_fast_q_vmstate, &nvme_fast_q[i], 1);
        nvme_fast_aer_cid[i] = qemu_get_be16(f);
    }
    return ret;
}

static int nvme_fast_put_globals(QEMUFile *f, void *pv, size_t size,
                                 const VMStateField *field, JSONWriter *vmdesc)
{
    int ret = 0;
    for (int i = 0; i < NVME_FAST_QS && !ret; i++) {
        ret = vmstate_save_state(f, &nvme_fast_q_vmstate, &nvme_fast_q[i], NULL);
        qemu_put_be16(f, nvme_fast_aer_cid[i]);
    }
    return ret;
}

static const VMStateInfo nvme_fast_globals_info = {
    .name = "nvme/queues",
    .get = nvme_fast_get_globals,
    .put = nvme_fast_put_globals,
};

static const VMStateDescription nvme_vmstate = {
    .name = "nvme",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = nvme_fast_pre_save,
    .post_load = nvme_fast_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_PCI_DEVICE(parent_obj, NvmeCtrl),
        VMSTATE_MSIX(parent_obj, NvmeCtrl),
        VMSTATE_BUFFER_UNSAFE(bar, NvmeCtrl, 1, sizeof(NvmeBar)),
        VMSTATE_BOOL(qs_created, NvmeCtrl),
        VMSTATE_UINT32(page_size, NvmeCtrl),
        VMSTATE_UINT16(page_bits, NvmeCtrl),
        VMSTATE_UINT16(max_prp_ents, NvmeCtrl),
        VMSTATE_UINT8(outstanding_aers, NvmeCtrl),
        VMSTATE_UINT32(irq_status, NvmeCtrl),
        VMSTATE_INT32(cq_pending, NvmeCtrl),
        VMSTATE_UINT64(host_timestamp, NvmeCtrl),
        VMSTATE_UINT64(timestamp_set_qemu_clock_ms, NvmeCtrl),
        VMSTATE_UINT64(starttime_ms, NvmeCtrl),
        VMSTATE_UINT16(temperature, NvmeCtrl),
        VMSTATE_UINT8(smart_critical_warning, NvmeCtrl),
        VMSTATE_UINT64(dbbuf_dbs, NvmeCtrl),
        VMSTATE_UINT64(dbbuf_eis, NvmeCtrl),
        VMSTATE_BOOL(dbbuf_enabled, NvmeCtrl),
        VMSTATE_UINT16(features.temp_thresh_hi, NvmeCtrl),
        VMSTATE_UINT16(features.temp_thresh_low, NvmeCtrl),
        VMSTATE_UINT32(features.async_config, NvmeCtrl),
        VMSTATE_BUFFER_UNSAFE(features.hbs, NvmeCtrl, 1,
                              sizeof(NvmeHostBehaviorSupport)),
        VMSTATE_UINT8(aer_mask, NvmeCtrl),
        VMSTATE_UINT32(dn, NvmeCtrl),
        {
            .name = "queues",
            .info = &nvme_fast_globals_info,
            .flags = VMS_SINGLE,
        },
        VMSTATE_END_OF_LIST()
    }
};
'''
assert old in s, 'vmstate not found'
s = s.replace(old, new)
if True:
    s = s.replace('#include "nvme.h"\n', '#include "migration/vmstate.h"\n#include "migration/qemu-file-types.h"\n#include "nvme.h"\n', 1)
open(p, 'w').write(s)
print('patched', p)

# usb-kbd held 16 events and dropped the rest without a word when the guest did not read for
# about 0.2 s, so typed commands lost characters and Enter.
h = sys.argv[1] + '/include/hw/input/hid.h'
s = open(h).read()
assert '#define QUEUE_LENGTH    16 ' in s or '#define QUEUE_LENGTH    1024 ' in s
open(h, 'w').write(s.replace('#define QUEUE_LENGTH    16 ', '#define QUEUE_LENGTH    1024 '))
print('patched', h)
