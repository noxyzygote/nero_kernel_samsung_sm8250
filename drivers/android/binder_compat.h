/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _DRIVERS_ANDROID_BINDER_COMPAT_H
#define _DRIVERS_ANDROID_BINDER_COMPAT_H

#include <linux/mm.h>
#include <linux/highmem.h>
#include <linux/slab.h>
#include <linux/shrinker.h>
#include <linux/list_lru.h>
#include <linux/task_work.h>
#include <linux/fdtable.h>
#include <linux/freezer.h>
#include <linux/security.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/rwsem.h>
#include <linux/rcupdate.h>

#ifdef CONFIG_HIGHMEM
#error "binder_compat.h assumes !CONFIG_HIGHMEM (arm64)"
#endif

#ifndef VISIBLE_IF_KUNIT
#define VISIBLE_IF_KUNIT static
#endif
#ifndef EXPORT_SYMBOL_IF_KUNIT
#define EXPORT_SYMBOL_IF_KUNIT(sym)
#endif

#ifndef TWA_RESUME
#define TWA_RESUME true
#endif

/* Minimal <linux/cleanup.h> lock guards for 4.19 */
#ifndef __cleanup
#define __cleanup(func) __attribute__((__cleanup__(func)))
#endif
#define __BINDER_CAT_I(a, b) a##b
#define __BINDER_CAT(a, b) __BINDER_CAT_I(a, b)

#define __BINDER_LOCK_GUARD_1(_name, _type, _lock, _unlock) \
typedef struct { _type *lock; } class_##_name##_t; \
static inline class_##_name##_t class_##_name##_constructor(_type *l) \
{ class_##_name##_t _t = { .lock = l }; _lock; return _t; } \
static inline void class_##_name##_destructor(class_##_name##_t *_T) \
{ if (_T->lock) { _unlock; } }

#define __BINDER_LOCK_GUARD_0(_name, _lock, _unlock) \
typedef struct { void *lock; } class_##_name##_t; \
static inline class_##_name##_t class_##_name##_constructor(void) \
{ class_##_name##_t _t = { .lock = (void *)1 }; _lock; return _t; } \
static inline void class_##_name##_destructor(class_##_name##_t *_T) \
{ if (_T->lock) { _unlock; } }

__BINDER_LOCK_GUARD_1(mutex, struct mutex, mutex_lock(_t.lock), mutex_unlock(_T->lock))
__BINDER_LOCK_GUARD_1(spinlock, spinlock_t, spin_lock(_t.lock), spin_unlock(_T->lock))
__BINDER_LOCK_GUARD_1(spinlock_irq, spinlock_t, spin_lock_irq(_t.lock), spin_unlock_irq(_T->lock))
__BINDER_LOCK_GUARD_1(rwsem_read, struct rw_semaphore, down_read(_t.lock), up_read(_T->lock))
__BINDER_LOCK_GUARD_1(rwsem_write, struct rw_semaphore, down_write(_t.lock), up_write(_T->lock))
__BINDER_LOCK_GUARD_0(rcu, rcu_read_lock(), rcu_read_unlock())

typedef struct { spinlock_t *lock; unsigned long flags; } class_spinlock_irqsave_t;
static inline class_spinlock_irqsave_t class_spinlock_irqsave_constructor(spinlock_t *l)
{
	class_spinlock_irqsave_t _t = { .lock = l };
	spin_lock_irqsave(_t.lock, _t.flags);
	return _t;
}
static inline void class_spinlock_irqsave_destructor(class_spinlock_irqsave_t *_T)
{
	if (_T->lock)
		spin_unlock_irqrestore(_T->lock, _T->flags);
}

#ifndef guard
#define guard(_name) \
	class_##_name##_t __BINDER_CAT(__guard_, __COUNTER__) \
	__cleanup(class_##_name##_destructor) __maybe_unused = \
	class_##_name##_constructor
#endif

#ifndef scoped_guard
#define scoped_guard(_name, ...) \
	for (class_##_name##_t __scope __cleanup(class_##_name##_destructor) = \
	     class_##_name##_constructor(__VA_ARGS__), *__done = NULL; \
	     !__done; __done = (void *)1)
#endif

/* MM & VMA helpers */
static inline struct vm_area_struct *vma_lookup(struct mm_struct *mm, unsigned long addr)
{
	struct vm_area_struct *vma = find_vma(mm, addr);
	if (vma && addr < vma->vm_start)
		vma = NULL;
	return vma;
}

static inline struct vm_area_struct *lock_vma_under_rcu(struct mm_struct *mm, unsigned long addr)
{
	return NULL;
}

static inline void vma_end_read(struct vm_area_struct *vma) {}

static inline void vm_flags_set(struct vm_area_struct *vma, vm_flags_t flags)
{
	vma->vm_flags |= flags;
}

static inline void vm_flags_clear(struct vm_area_struct *vma, vm_flags_t flags)
{
	vma->vm_flags &= ~flags;
}

static inline void vm_flags_mod(struct vm_area_struct *vma, vm_flags_t set, vm_flags_t clear)
{
	vma->vm_flags = (vma->vm_flags | set) & ~clear;
}

static inline void zap_page_range_single(struct vm_area_struct *vma,
					 unsigned long address, unsigned long size,
					 struct zap_details *details)
{
	zap_page_range(vma, address, size);
}

static inline void *kmap_local_page(struct page *page)
{
	return page_address(page);
}

static inline void kunmap_local(const void *vaddr) {}

static inline void memset_page(struct page *page, size_t offset, int val, size_t bytes)
{
	memset(page_address(page) + offset, val, bytes);
}

static inline long binder_get_mapped_page_nofault(struct mm_struct *mm,
						  unsigned long addr,
						  struct page **pagep)
{
	struct vm_area_struct *vma = vma_lookup(mm, addr);
	struct page *page;

	if (!vma)
		return 0;
	page = follow_page(vma, addr, FOLL_GET);
	if (IS_ERR_OR_NULL(page))
		return IS_ERR(page) ? PTR_ERR(page) : 0;
	*pagep = page;
	return 1;
}

/* FD, LSM, binderfs & hlist helpers */
static inline struct file *file_close_fd(unsigned int fd)
{
	struct file *file = NULL;

	__close_fd_get_file(fd, &file);
	return file;
}

struct binder_lsm_context {
	char *context;
	u32 len;
};

static inline int binder_secid_to_secctx(u32 secid, struct binder_lsm_context *cp)
{
	return security_secid_to_secctx(secid, &cp->context, &cp->len);
}

static inline void binder_release_secctx(struct binder_lsm_context *cp)
{
	security_release_secctx(cp->context, cp->len);
}

#ifdef CONFIG_ANDROID_BINDERFS
extern void binderfs_remove_file(struct dentry *dentry);
#else
static inline void binderfs_remove_file(struct dentry *dentry) {}
#endif

static inline size_t hlist_count_nodes(struct hlist_head *head)
{
	struct hlist_node *pos;
	size_t count = 0;

	hlist_for_each(pos, head)
		count++;
	return count;
}

/* Shrinker 6.7+ shim over 4.19 register_shrinker() */
static inline struct shrinker *binder_shrinker_alloc(unsigned int flags, const char *fmt, ...)
{
	struct shrinker *s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (s)
		s->seeks = DEFAULT_SEEKS;
	return s;
}
#define shrinker_alloc(flags, fmt, ...) binder_shrinker_alloc((flags), (fmt), ##__VA_ARGS__)

static inline void shrinker_register(struct shrinker *s)
{
	WARN_ON(register_shrinker(s));
}

static inline void shrinker_free(struct shrinker *s)
{
	if (s) {
		unregister_shrinker(s);
		kfree(s);
	}
}

#define list_lru_add_obj(lru, item) list_lru_add((lru), (item))
#define list_lru_del_obj(lru, item) list_lru_del((lru), (item))

/* Desativa switcher C/Rust do GKI 6.18 */
#define binder_use_rust 0
static inline void binder_remove_trace_events(struct module *module) {}

/* Stubs dos Android Vendor Hooks do GKI 6.18 */
#define trace_android_vh_alloc_oem_binder_struct(...) do { } while (0)
#define trace_android_vh_binder_alloc_new_buf_locked(...) do { } while (0)
#define trace_android_vh_binder_before_restore_priority(...) do { } while (0)
#define trace_android_vh_binder_buffer_release(...) do { } while (0)
#define trace_android_vh_binder_check_special_work(...) do { } while (0)
#define trace_android_vh_binder_del_ref(...) do { } while (0)
#define trace_android_vh_binder_free_proc(...) do { } while (0)
#define trace_android_vh_binder_has_proc_work_ilocked(...) do { } while (0)
#define trace_android_vh_binder_has_special_work_ilocked(...) do { } while (0)
#define trace_android_vh_binder_ioctl_end(...) do { } while (0)
#define trace_android_vh_binder_list_add_work(...) do { } while (0)
#define trace_android_vh_binder_looper_exited(...) do { } while (0)
#define trace_android_vh_binder_new_ref(...) do { } while (0)
#define trace_android_vh_binder_preset(...) do { } while (0)
#define trace_android_vh_binder_proc_transaction(...) do { } while (0)
#define trace_android_vh_binder_proc_transaction_finish(...) do { } while (0)
#define trace_android_vh_binder_reply(...) do { } while (0)
#define trace_android_vh_binder_restore_priority(...) do { } while (0)
#define trace_android_vh_binder_select_special_worklist(...) do { } while (0)
#define trace_android_vh_binder_set_priority(...) do { } while (0)
#define trace_android_vh_binder_skip_set_priority(...) do { } while (0)
#define trace_android_vh_binder_spawn_new_thread(...) do { } while (0)
#define trace_android_vh_binder_special_task(...) do { } while (0)
#define trace_android_vh_binder_thread_read(...) do { } while (0)
#define trace_android_vh_binder_trans(...) do { } while (0)
#define trace_android_vh_binder_transaction_init(...) do { } while (0)
#define trace_android_vh_binder_transaction_priority(...) do { } while (0)
#define trace_android_vh_binder_transaction_received(...) do { } while (0)
#define trace_android_vh_binder_wait_for_work(...) do { } while (0)
#define trace_android_vh_free_oem_binder_struct(...) do { } while (0)
#define trace_android_vh_sync_txn_recvd(...) do { } while (0)

#endif /* _DRIVERS_ANDROID_BINDER_COMPAT_H */
