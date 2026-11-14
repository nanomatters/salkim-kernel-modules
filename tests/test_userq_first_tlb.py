#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Exercise the production first-UserQ TLB transition without a GPU."""
import os
from pathlib import Path
import re
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(os.environ.get('AMDGPU_TEST_ROOT', Path(__file__).resolve().parents[1]))
AMD = ROOT / 'amdgpu/drivers/gpu/drm/amd/amdgpu'


def function(filename, name):
    source = (AMD / filename).read_text()
    match = re.search(r'^(?:static )?int\s+' + name + r'\([^;]*?\)\n\{.*?^\}',
                      source, re.M | re.S)
    if match is None:
        raise AssertionError(name)
    return match.group()


class FirstUserqTlbTests(unittest.TestCase):
    def test_transition_order_and_failures(self):
        source = HARNESS.replace('ACTUAL_SOURCE',
                                 function('amdgpu_vm.c', 'amdgpu_vm_enable_tlb_fences'))
        command = shlex.split(os.environ.get('CC', 'cc'))
        command += ['-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror',
                    '-Wno-unused-parameter']
        if os.environ.get('USERQ_TEST_SANITIZERS'):
            command += ['-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                        '-fno-sanitize-recover=all']
        with tempfile.TemporaryDirectory(prefix='first-userq-tlb-') as temporary:
            path = Path(temporary)
            (path / 'test.c').write_text(source)
            subprocess.run(command + [str(path / 'test.c'), '-o', str(path / 'test')],
                           check=True, timeout=30)
            subprocess.run([str(path / 'test')], check=True, timeout=30)

    def test_create_waits_before_doorbell_acquisition(self):
        create = function('amdgpu_userq.c', 'amdgpu_userq_create')
        reserve = create.index('amdgpu_bo_reserve(fpriv->vm.root.bo,')
        enable = create.index('amdgpu_vm_enable_tlb_fences(adev, &fpriv->vm)')
        unreserve = create.index('amdgpu_bo_unreserve(fpriv->vm.root.bo);', enable)
        doorbell = create.index('amdgpu_userq_get_doorbell_index')
        self.assertLess(reserve, enable)
        self.assertLess(enable, unreserve)
        self.assertLess(unreserve, doorbell)
        self.assertRegex(create[unreserve:doorbell], r'if \(r\)\s*goto free_fence_drv;')


HARNESS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#define DMA_RESV_USAGE_BOOKKEEP 3
#define AMDGPU_FENCE_OWNER_VM 9
struct dma_fence { bool scheduled; unsigned event; };
struct drm_sched_fence { struct dma_fence base; unsigned owner; };
struct dma_resv { bool held; unsigned count; struct dma_fence *fences[6]; };
struct dma_resv_iter { unsigned index; };
struct amdgpu_bo { struct { struct { struct dma_resv *resv; } base; } tbo; };
struct amdgpu_vm {
    struct { struct amdgpu_bo *bo; } root;
    bool need_tlb_fence, eviction_locked;
    struct dma_fence *last_bind, *last_unlocked;
    unsigned pasid;
};
struct amdgpu_device { int unused; };
static struct amdgpu_vm *active;
static unsigned events[16], event_count, fail_event, flushes, locks, unlocks, publications;
static void dma_resv_assert_held(struct dma_resv *resv) { assert(resv->held); }
static void amdgpu_vm_eviction_lock(struct amdgpu_vm *vm)
{ assert(!vm->eviction_locked); vm->eviction_locked = true; locks++; }
static void amdgpu_vm_eviction_unlock(struct amdgpu_vm *vm)
{ assert(vm->eviction_locked); vm->eviction_locked = false; unlocks++; }
static int event(unsigned value)
{
    assert(active->eviction_locked && !active->need_tlb_fence);
    assert(event_count < 16);
    events[event_count++] = value;
    return fail_event == value ? -EINTR : 0;
}
static int dma_fence_wait(struct dma_fence *fence, bool interruptible)
{ assert(interruptible); return event(fence->event); }
static int amdgpu_vm_batch_status(struct amdgpu_vm *vm) { return event(2); }
static struct drm_sched_fence *to_drm_sched_fence(struct dma_fence *fence)
{ return fence->scheduled ? (struct drm_sched_fence *)fence : NULL; }
#define dma_resv_for_each_fence(cursor, resv, usage, fence) \
    for ((cursor)->index = 0; (cursor)->index < (resv)->count && \
         ((fence) = (resv)->fences[(cursor)->index], true); (cursor)->index++)
static int amdgpu_gmc_flush_gpu_tlb_pasid(struct amdgpu_device *adev, unsigned pasid,
                                        unsigned type, bool all_hub, unsigned instance)
{
    assert(pasid == active->pasid && type == 2 && all_hub && !instance);
    flushes++;
    return event(6);
}
static void publish(bool *value, bool enabled)
{
    assert(active->eviction_locked && flushes && !fail_event && enabled);
    *value = enabled;
    publications++;
}
#define WRITE_ONCE(value, enabled) publish(&(value), enabled)
ACTUAL_SOURCE
static unsigned cases;
static void run(unsigned failure, unsigned vm_fences, bool enabled)
{
    struct dma_resv resv = {.held = true};
    struct amdgpu_bo bo = {.tbo.base.resv = &resv};
    struct dma_fence bind = {.event = 1}, unlocked = {.event = 3};
    struct dma_fence non_scheduler = {.event = 11};
    struct drm_sched_fence rendering = {.base = {.scheduled = true, .event = 12}, .owner = 100};
    struct drm_sched_fence eviction = {.base = {.scheduled = true, .event = 13}, .owner = 101};
    struct drm_sched_fence vm_updates[2] = {
        {.base = {.scheduled = true, .event = 4}, .owner = AMDGPU_FENCE_OWNER_VM},
        {.base = {.scheduled = true, .event = 5}, .owner = AMDGPU_FENCE_OWNER_VM},
    };
    resv.fences[resv.count++] = &non_scheduler;
    resv.fences[resv.count++] = &rendering.base;
    for (unsigned i = 0; i < vm_fences; ++i)
        resv.fences[resv.count++] = &vm_updates[i].base;
    resv.fences[resv.count++] = &eviction.base;
    struct amdgpu_vm vm = {.root.bo = &bo, .last_bind = &bind,
                           .last_unlocked = &unlocked, .pasid = 37,
                           .need_tlb_fence = enabled};
    struct amdgpu_device device = {0};
    active = &vm;
    event_count = flushes = locks = unlocks = publications = 0;
    fail_event = failure;
    memset(events, 0, sizeof(events));
    int result = amdgpu_vm_enable_tlb_fences(&device, &vm);
    assert(!vm.eviction_locked && resv.held);
    if (enabled) {
        assert(!result && !event_count && !locks && !unlocks && !publications);
    } else {
        unsigned expected[] = {1, 2, 3, 4, 5, 6};
        unsigned index = 0;
        for (unsigned i = 0; i < 6; ++i) {
            if ((expected[i] == 4 && vm_fences < 1) || (expected[i] == 5 && vm_fences < 2))
                continue;
            assert(index < event_count && events[index++] == expected[i]);
            if (failure == expected[i])
                break;
        }
        assert(index == event_count && locks == 1 && unlocks == 1);
        assert(result == (failure ? -EINTR : 0));
        assert(vm.need_tlb_fence == !failure && publications == !failure);
        assert(flushes == (!failure || failure == 6));
        if (!failure) {
            unsigned before = event_count;
            assert(!amdgpu_vm_enable_tlb_fences(&device, &vm));
            assert(event_count == before && locks == 1 && flushes == 1 && publications == 1);
        }
    }
    cases++;
}
int main(void)
{
    for (unsigned count = 0; count <= 2; ++count)
        run(0, count, false);
    for (unsigned failure = 1; failure <= 6; ++failure)
        run(failure, 2, false);
    run(0, 2, true);
    printf("%u first-UserQ TLB transition cases passed\n", cases);
    return 0;
}
'''

if __name__ == '__main__':
    unittest.main()
