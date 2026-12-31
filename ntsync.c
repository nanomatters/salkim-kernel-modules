// SPDX-License-Identifier: GPL-2.0-only
/* Modified for Salkim IOCP support, 2026-10-29. */
/*
 * ntsync.c - Kernel driver for NT synchronization primitives
 *
 * Copyright (C) 2024 Elizabeth Figura <zfigura@codeweavers.com>
 */

#include <linux/anon_inodes.h>
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/cred.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/highmem.h>
#include <linux/hrtimer.h>
#include <linux/kthread.h>
#include <linux/ktime.h>
#include <linux/magic.h>
#include <linux/mm.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/overflow.h>
#include <linux/pagemap.h>
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/time_namespace.h>
#include <linux/uio.h>
#include <linux/workqueue.h>
#include <uapi/linux/ntsync.h>

#define NTSYNC_NAME	"ntsync"
#define NTSYNC_IOCP_MAX_DEPTH	65536
#define NTSYNC_MAX_FILE_READS	256
#define NTSYNC_SEM_WAKE_BATCH	32

enum ntsync_type {
	NTSYNC_TYPE_SEM,
	NTSYNC_TYPE_MUTEX,
	NTSYNC_TYPE_EVENT,
	NTSYNC_TYPE_IOCP,
};

struct ntsync_iocp_entry {
	struct list_head node;
	struct ntsync_iocp_packet packet;
	__u64 sequence;
};

/*
 * Individual synchronization primitives are represented by
 * struct ntsync_obj, and each primitive is backed by a file.
 *
 * The whole namespace is represented by a struct ntsync_device also
 * backed by a file.
 *
 * Both rely on struct file for reference counting. Individual
 * ntsync_obj objects take a reference to the device when created.
 * Wait operations take a reference to each object being waited on for
 * the duration of the wait.
 */

struct ntsync_obj {
	spinlock_t lock;
	int dev_locked;

	enum ntsync_type type;

	struct file *file;
	struct ntsync_device *dev;

	/* The following fields are protected by the object lock. */
	union {
		struct {
			__u32 count;
			__u32 max;
		} sem;
		struct {
			__u32 count;
			pid_t owner;
			bool ownerdead;
		} mutex;
		struct {
			bool manual;
			bool signaled;
			bool file_enabled;
			bool skip_event;
			bool prefer_direct;
			struct ntsync_obj *port;
			__u64 key;
			struct list_head reads;
			unsigned int nr_reads;
		} event;
		struct {
			struct list_head queue;
			/* Blocking removers are served in LIFO order. */
			struct list_head remove_waiters;
			__u32 concurrency;
			__u64 generation;
			__u64 sequence;
			__u32 depth;
			atomic_t pending;
			bool shutdown;
		} iocp;
	} u;

	/*
	 * any_waiters is protected by the object lock, but all_waiters is
	 * protected by the device wait_all_lock.
	 */
	struct list_head any_waiters;
	struct list_head all_waiters;

	/*
	 * Hint describing how many tasks are queued on this object in a
	 * wait-all operation.
	 *
	 * Any time we do a wake, we may need to wake "all" waiters as well as
	 * "any" waiters. In order to atomically wake "all" waiters, we must
	 * lock all of the objects, and that means grabbing the wait_all_lock
	 * below (and, due to lock ordering rules, before locking this object).
	 * However, wait-all is a rare operation, and grabbing the wait-all
	 * lock for every wake would create unnecessary contention.
	 * Therefore we first check whether all_hint is zero, and, if it is,
	 * we skip trying to wake "all" waiters.
	 *
	 * Since wait requests must originate from user-space threads, we're
	 * limited here by PID_MAX_LIMIT, so there's no risk of overflow.
	 */
	atomic_t all_hint;
};

struct ntsync_q_entry {
	struct list_head node;
	struct ntsync_q *q;
	struct ntsync_obj *obj;
	__u32 index;
};

struct ntsync_q {
	struct task_struct *task;
	__u32 owner;

	/*
	 * Protected via atomic_try_cmpxchg(). Only the thread that wins the
	 * compare-and-swap may actually change object states and wake this
	 * task.
	 */
	atomic_t signaled;

	bool all;
	bool ownerdead;
	__u32 count;
	struct ntsync_iocp_entry *iocp_entry;
	struct ntsync_q_entry entries[];
};

struct ntsync_device {
	/* Allocate a separate read queue on first use of each NT instance. */
	struct mutex read_lock;
	struct workqueue_struct *read_wq;

	/*
	 * Wait-all operations must atomically grab all objects, and be totally
	 * ordered with respect to each other and wait-any operations.
	 * If one thread is trying to acquire several objects, another thread
	 * cannot touch the object at the same time.
	 *
	 * This device-wide lock is used to serialize wait-for-all
	 * operations, and operations on an object that is involved in a
	 * wait-for-all.
	 */
	struct mutex wait_all_lock;

	struct file *file;
};

/*
 * Single objects are locked using obj->lock.
 *
 * Multiple objects are 'locked' while holding dev->wait_all_lock.
 * In this case however, individual objects are not locked by holding
 * obj->lock, but by setting obj->dev_locked.
 *
 * This means that in order to lock a single object, the sequence is slightly
 * more complicated than usual. Specifically it needs to check obj->dev_locked
 * after acquiring obj->lock, if set, it needs to drop the lock and acquire
 * dev->wait_all_lock in order to serialize against the multi-object operation.
 */

static void dev_lock_obj(struct ntsync_device *dev, struct ntsync_obj *obj)
{
	lockdep_assert_held(&dev->wait_all_lock);
	lockdep_assert(obj->dev == dev);
	spin_lock(&obj->lock);
	/*
	 * By setting obj->dev_locked inside obj->lock, it is ensured that
	 * anyone holding obj->lock must see the value.
	 */
	obj->dev_locked = 1;
	spin_unlock(&obj->lock);
}

static void dev_unlock_obj(struct ntsync_device *dev, struct ntsync_obj *obj)
{
	lockdep_assert_held(&dev->wait_all_lock);
	lockdep_assert(obj->dev == dev);
	spin_lock(&obj->lock);
	obj->dev_locked = 0;
	spin_unlock(&obj->lock);
}

static void obj_lock(struct ntsync_obj *obj)
{
	struct ntsync_device *dev = obj->dev;

	for (;;) {
		spin_lock(&obj->lock);
		if (likely(!obj->dev_locked))
			break;

		spin_unlock(&obj->lock);
		mutex_lock(&dev->wait_all_lock);
		spin_lock(&obj->lock);
		/*
		 * obj->dev_locked should be set and released under the same
		 * wait_all_lock section, since we now own this lock, it should
		 * be clear.
		 */
		lockdep_assert(!obj->dev_locked);
		spin_unlock(&obj->lock);
		mutex_unlock(&dev->wait_all_lock);
	}
}

static void obj_unlock(struct ntsync_obj *obj)
{
	spin_unlock(&obj->lock);
}

static bool ntsync_lock_obj(struct ntsync_device *dev, struct ntsync_obj *obj)
{
	bool all;

	obj_lock(obj);
	all = atomic_read(&obj->all_hint);
	if (unlikely(all)) {
		obj_unlock(obj);
		mutex_lock(&dev->wait_all_lock);
		dev_lock_obj(dev, obj);
	}

	return all;
}

static void ntsync_unlock_obj(struct ntsync_device *dev, struct ntsync_obj *obj, bool all)
{
	if (all) {
		dev_unlock_obj(dev, obj);
		mutex_unlock(&dev->wait_all_lock);
	} else {
		obj_unlock(obj);
	}
}

#define ntsync_assert_held(obj) \
	lockdep_assert((lockdep_is_held(&(obj)->lock) != LOCK_STATE_NOT_HELD) || \
		       ((lockdep_is_held(&(obj)->dev->wait_all_lock) != LOCK_STATE_NOT_HELD) && \
			(obj)->dev_locked))

static bool is_signaled(struct ntsync_obj *obj, __u32 owner)
{
	ntsync_assert_held(obj);

	switch (obj->type) {
	case NTSYNC_TYPE_SEM:
		return !!obj->u.sem.count;
	case NTSYNC_TYPE_MUTEX:
		if (obj->u.mutex.owner && obj->u.mutex.owner != owner)
			return false;
		return obj->u.mutex.count < UINT_MAX;
	case NTSYNC_TYPE_EVENT:
		return obj->u.event.signaled;
	case NTSYNC_TYPE_IOCP:
		return obj->u.iocp.depth || obj->u.iocp.shutdown;
	}

	WARN(1, "bad object type %#x\n", obj->type);
	return false;
}

/*
 * "locked_obj" is an optional pointer to an object which is already locked and
 * should not be locked again. This is necessary so that changing an object's
 * state and waking it can be a single atomic operation.
 */
static void try_wake_all(struct ntsync_device *dev, struct ntsync_q *q,
			 struct ntsync_obj *locked_obj)
{
	__u32 count = q->count;
	bool can_wake = true;
	int signaled = -1;
	__u32 i;

	lockdep_assert_held(&dev->wait_all_lock);
	if (locked_obj)
		lockdep_assert(locked_obj->dev_locked);

	for (i = 0; i < count; i++) {
		if (q->entries[i].obj != locked_obj)
			dev_lock_obj(dev, q->entries[i].obj);
	}

	for (i = 0; i < count; i++) {
		if (!is_signaled(q->entries[i].obj, q->owner)) {
			can_wake = false;
			break;
		}
	}

	if (can_wake && atomic_try_cmpxchg(&q->signaled, &signaled, 0)) {
		for (i = 0; i < count; i++) {
			struct ntsync_obj *obj = q->entries[i].obj;

			switch (obj->type) {
			case NTSYNC_TYPE_SEM:
				obj->u.sem.count--;
				break;
			case NTSYNC_TYPE_MUTEX:
				if (obj->u.mutex.ownerdead)
					q->ownerdead = true;
				obj->u.mutex.ownerdead = false;
				obj->u.mutex.count++;
				obj->u.mutex.owner = q->owner;
				break;
			case NTSYNC_TYPE_EVENT:
				if (!obj->u.event.manual)
					obj->u.event.signaled = false;
				break;
			case NTSYNC_TYPE_IOCP:
				break;
			}
		}
		wake_up_process(q->task);
	}

	for (i = 0; i < count; i++) {
		if (q->entries[i].obj != locked_obj)
			dev_unlock_obj(dev, q->entries[i].obj);
	}
}

static void try_wake_all_obj(struct ntsync_device *dev, struct ntsync_obj *obj)
{
	struct ntsync_q_entry *entry;

	lockdep_assert_held(&dev->wait_all_lock);
	lockdep_assert(obj->dev_locked);

	list_for_each_entry(entry, &obj->all_waiters, node)
		try_wake_all(dev, entry->q, obj);
}

static void wake_any_waiter(struct ntsync_q_entry *entry)
{
	struct task_struct *task = entry->q->task;

	if (task != current)
		wake_up_process(task);

	/*
	 * Publish the result even if the waiter has not gone to sleep yet.
	 * The waiter can free the wait request as soon as it sees the unlink.
	 */
	list_del_init_careful(&entry->node);
}

/* Also used for the alert entry of wait-all and completion port waits. */
static void unqueue_any_waiter(struct ntsync_device *dev, struct ntsync_q_entry *entry)
{
	struct ntsync_obj *obj = entry->obj;
	bool all;

	if (list_empty_careful(&entry->node))
		return;

	all = ntsync_lock_obj(dev, obj);
	list_del_init(&entry->node);
	ntsync_unlock_obj(dev, obj, all);
}

static unsigned int try_wake_any_sem(struct ntsync_obj *sem, struct task_struct **tasks)
{
	struct ntsync_q_entry *entry, *next;
	unsigned int count = 0;

	ntsync_assert_held(sem);
	lockdep_assert(sem->type == NTSYNC_TYPE_SEM);

	list_for_each_entry_safe(entry, next, &sem->any_waiters, node) {
		struct ntsync_q *q = entry->q;
		int signaled = -1;

		if (!sem->u.sem.count)
			break;

		if (atomic_try_cmpxchg(&q->signaled, &signaled, entry->index)) {
			sem->u.sem.count--;

			/*
			 * Defer at most the last batch, keeping wakeups in queue
			 * order. Only the task reference survives the unlink.
			 */
			if (tasks && sem->u.sem.count < NTSYNC_SEM_WAKE_BATCH) {
				tasks[count++] = get_task_struct(q->task);
				list_del_init_careful(&entry->node);
			} else {
				wake_any_waiter(entry);
			}
		}
	}
	return count;
}

static void try_wake_any_mutex(struct ntsync_obj *mutex)
{
	struct ntsync_q_entry *entry, *next;

	ntsync_assert_held(mutex);
	lockdep_assert(mutex->type == NTSYNC_TYPE_MUTEX);

	list_for_each_entry_safe(entry, next, &mutex->any_waiters, node) {
		struct ntsync_q *q = entry->q;
		int signaled = -1;

		if (mutex->u.mutex.count == UINT_MAX)
			break;
		if (mutex->u.mutex.owner && mutex->u.mutex.owner != q->owner)
			continue;

		if (atomic_try_cmpxchg(&q->signaled, &signaled, entry->index)) {
			if (mutex->u.mutex.ownerdead)
				q->ownerdead = true;
			mutex->u.mutex.ownerdead = false;
			mutex->u.mutex.count++;
			mutex->u.mutex.owner = q->owner;
			wake_any_waiter(entry);
		}
	}
}

static void try_wake_any_event(struct ntsync_obj *event)
{
	struct ntsync_q_entry *entry, *next;

	ntsync_assert_held(event);
	lockdep_assert(event->type == NTSYNC_TYPE_EVENT);

	list_for_each_entry_safe(entry, next, &event->any_waiters, node) {
		struct ntsync_q *q = entry->q;
		int signaled = -1;

		if (!event->u.event.signaled)
			break;

		if (atomic_try_cmpxchg(&q->signaled, &signaled, entry->index)) {
			if (!event->u.event.manual)
				event->u.event.signaled = false;
			wake_any_waiter(entry);
		}
	}
}

static void try_wake_any_iocp(struct ntsync_obj *iocp)
{
	struct ntsync_q_entry *entry, *next;

	ntsync_assert_held(iocp);
	lockdep_assert(iocp->type == NTSYNC_TYPE_IOCP);

	list_for_each_entry_safe(entry, next, &iocp->any_waiters, node) {
		struct ntsync_q *q = entry->q;
		int signaled = -1;

		if (!iocp->u.iocp.depth && !iocp->u.iocp.shutdown)
			break;

		if (atomic_try_cmpxchg(&q->signaled, &signaled, entry->index))
			wake_any_waiter(entry);
	}
}

static void dispatch_iocp_packets(struct ntsync_device *dev,
				  struct ntsync_obj *iocp, bool all)
{
	struct ntsync_q_entry *entry, *next;

	ntsync_assert_held(iocp);
	lockdep_assert(iocp->type == NTSYNC_TYPE_IOCP);

	if (iocp->u.iocp.shutdown) {
		list_for_each_entry_safe(entry, next,
					 &iocp->u.iocp.remove_waiters, node) {
			struct ntsync_q *q = entry->q;
			int signaled = -1;

			list_del_init(&entry->node);
			q->iocp_entry = NULL;
			if (atomic_try_cmpxchg(&q->signaled, &signaled, 0))
				wake_up_process(q->task);
		}
	} else {
		while (iocp->u.iocp.depth &&
		       !list_empty(&iocp->u.iocp.remove_waiters)) {
			struct ntsync_iocp_entry *packet;
			bool assigned = false;

			packet = list_first_entry(&iocp->u.iocp.queue,
						  struct ntsync_iocp_entry, node);
			list_for_each_entry_safe(entry, next,
						 &iocp->u.iocp.remove_waiters, node) {
				struct ntsync_q *q = entry->q;
				int signaled = -1;

				/*
				 * Keep failed claims off the list; another wake source
				 * already owns that waiter.
				 */
				list_del_init(&entry->node);
				q->iocp_entry = packet;
				if (atomic_try_cmpxchg(&q->signaled, &signaled, 0)) {
					list_del_init(&packet->node);
					iocp->u.iocp.depth--;
					wake_up_process(q->task);
					assigned = true;
					break;
				}
				q->iocp_entry = NULL;
			}
			if (!assigned)
				break;
		}
	}

	if (!is_signaled(iocp, 0))
		return;

	if (all)
		try_wake_all_obj(dev, iocp);
	try_wake_any_iocp(iocp);
}

static void requeue_iocp_packet(struct ntsync_obj *iocp,
				struct ntsync_iocp_entry *entry)
{
	struct list_head *pos;

	ntsync_assert_held(iocp);

	/* Concurrent reservations can be returned in any order. */
	list_for_each(pos, &iocp->u.iocp.queue) {
		struct ntsync_iocp_entry *queued;

		queued = list_entry(pos, struct ntsync_iocp_entry, node);
		if ((__s64)(entry->sequence - queued->sequence) < 0)
			break;
	}
	list_move_tail(&entry->node, pos);
	iocp->u.iocp.depth++;
}

static void return_iocp_packet(struct ntsync_obj *iocp,
			       struct ntsync_iocp_entry *entry)
{
	struct ntsync_device *dev = iocp->dev;
	bool discard, all;

	if (!entry)
		return;

	all = ntsync_lock_obj(dev, iocp);
	discard = iocp->u.iocp.shutdown;
	if (!discard) {
		requeue_iocp_packet(iocp, entry);
		dispatch_iocp_packets(dev, iocp, all);
	} else {
		atomic_dec(&iocp->u.iocp.pending);
	}
	ntsync_unlock_obj(dev, iocp, all);

	if (discard)
		kfree(entry);
}

/*
 * Actually change the semaphore state, returning -EOVERFLOW if it is made
 * invalid.
 */
static int release_sem_state(struct ntsync_obj *sem, __u32 count)
{
	__u32 sum;

	ntsync_assert_held(sem);

	if (check_add_overflow(sem->u.sem.count, count, &sum) ||
	    sum > sem->u.sem.max)
		return -EOVERFLOW;

	sem->u.sem.count = sum;
	return 0;
}

static int ntsync_sem_release(struct ntsync_obj *sem, void __user *argp)
{
	struct ntsync_device *dev = sem->dev;
	struct task_struct *tasks[NTSYNC_SEM_WAKE_BATCH];
	unsigned int count = 0, i;
	__u32 __user *user_args = argp;
	__u32 prev_count;
	__u32 args;
	bool all;
	int ret;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;

	if (sem->type != NTSYNC_TYPE_SEM)
		return -EINVAL;

	all = ntsync_lock_obj(dev, sem);

	prev_count = sem->u.sem.count;
	ret = release_sem_state(sem, args);
	if (!ret) {
		if (all)
			try_wake_all_obj(dev, sem);
		count = try_wake_any_sem(sem, all || IS_ENABLED(CONFIG_PREEMPT_RT) ? NULL : tasks);
	}

	if (count) {
		/* Avoid a scheduling gap between dropping the lock and waking. */
		preempt_disable();
		ntsync_unlock_obj(dev, sem, false);
		for (i = 0; i < count; i++) {
			wake_up_process(tasks[i]);
			put_task_struct(tasks[i]);
		}
		preempt_enable();
	} else {
		ntsync_unlock_obj(dev, sem, all);
	}

	if (!ret && put_user(prev_count, user_args))
		ret = -EFAULT;

	return ret;
}

/*
 * Actually change the mutex state, returning -EPERM if not the owner.
 */
static int unlock_mutex_state(struct ntsync_obj *mutex,
			      const struct ntsync_mutex_args *args)
{
	ntsync_assert_held(mutex);

	if (mutex->u.mutex.owner != args->owner)
		return -EPERM;

	if (!--mutex->u.mutex.count)
		mutex->u.mutex.owner = 0;
	return 0;
}

static int ntsync_mutex_unlock(struct ntsync_obj *mutex, void __user *argp)
{
	struct ntsync_mutex_args __user *user_args = argp;
	struct ntsync_device *dev = mutex->dev;
	struct ntsync_mutex_args args;
	__u32 prev_count;
	bool all;
	int ret;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (!args.owner)
		return -EINVAL;

	if (mutex->type != NTSYNC_TYPE_MUTEX)
		return -EINVAL;

	all = ntsync_lock_obj(dev, mutex);

	prev_count = mutex->u.mutex.count;
	ret = unlock_mutex_state(mutex, &args);
	if (!ret) {
		if (all)
			try_wake_all_obj(dev, mutex);
		try_wake_any_mutex(mutex);
	}

	ntsync_unlock_obj(dev, mutex, all);

	if (!ret && put_user(prev_count, &user_args->count))
		ret = -EFAULT;

	return ret;
}

/*
 * Actually change the mutex state to mark its owner as dead,
 * returning -EPERM if not the owner.
 */
static int kill_mutex_state(struct ntsync_obj *mutex, __u32 owner)
{
	ntsync_assert_held(mutex);

	if (mutex->u.mutex.owner != owner)
		return -EPERM;

	mutex->u.mutex.ownerdead = true;
	mutex->u.mutex.owner = 0;
	mutex->u.mutex.count = 0;
	return 0;
}

static int ntsync_mutex_kill(struct ntsync_obj *mutex, void __user *argp)
{
	struct ntsync_device *dev = mutex->dev;
	__u32 owner;
	bool all;
	int ret;

	if (get_user(owner, (__u32 __user *)argp))
		return -EFAULT;
	if (!owner)
		return -EINVAL;

	if (mutex->type != NTSYNC_TYPE_MUTEX)
		return -EINVAL;

	all = ntsync_lock_obj(dev, mutex);

	ret = kill_mutex_state(mutex, owner);
	if (!ret) {
		if (all)
			try_wake_all_obj(dev, mutex);
		try_wake_any_mutex(mutex);
	}

	ntsync_unlock_obj(dev, mutex, all);

	return ret;
}

static void set_event_locked(struct ntsync_obj *event, bool all)
{
	event->u.event.signaled = true;
	if (all)
		try_wake_all_obj(event->dev, event);
	try_wake_any_event(event);
}

static __u32 change_event(struct ntsync_obj *event, bool set, bool pulse)
{
	struct ntsync_device *dev = event->dev;
	__u32 prev_state;
	bool all;

	all = ntsync_lock_obj(dev, event);
	prev_state = event->u.event.signaled;
	if (set)
		set_event_locked(event, all);
	if (!set || pulse)
		event->u.event.signaled = false;
	ntsync_unlock_obj(dev, event, all);

	return prev_state;
}

static int ntsync_event_change(struct ntsync_obj *event, void __user *argp, bool set, bool pulse)
{
	__u32 prev_state;

	if (event->type != NTSYNC_TYPE_EVENT)
		return -EINVAL;
	prev_state = change_event(event, set, pulse);
	return put_user(prev_state, (__u32 __user *)argp);
}

static int ntsync_sem_read(struct ntsync_obj *sem, void __user *argp)
{
	struct ntsync_sem_args __user *user_args = argp;
	struct ntsync_device *dev = sem->dev;
	struct ntsync_sem_args args;
	bool all;

	if (sem->type != NTSYNC_TYPE_SEM)
		return -EINVAL;

	all = ntsync_lock_obj(dev, sem);

	args.count = sem->u.sem.count;
	args.max = sem->u.sem.max;

	ntsync_unlock_obj(dev, sem, all);

	if (copy_to_user(user_args, &args, sizeof(args)))
		return -EFAULT;
	return 0;
}

static int ntsync_mutex_read(struct ntsync_obj *mutex, void __user *argp)
{
	struct ntsync_mutex_args __user *user_args = argp;
	struct ntsync_device *dev = mutex->dev;
	struct ntsync_mutex_args args;
	bool all;
	int ret;

	if (mutex->type != NTSYNC_TYPE_MUTEX)
		return -EINVAL;

	all = ntsync_lock_obj(dev, mutex);

	args.count = mutex->u.mutex.count;
	args.owner = mutex->u.mutex.owner;
	ret = mutex->u.mutex.ownerdead ? -EOWNERDEAD : 0;

	ntsync_unlock_obj(dev, mutex, all);

	if (copy_to_user(user_args, &args, sizeof(args)))
		return -EFAULT;
	return ret;
}

static int ntsync_event_read(struct ntsync_obj *event, void __user *argp)
{
	struct ntsync_event_args __user *user_args = argp;
	struct ntsync_device *dev = event->dev;
	struct ntsync_event_args args;
	bool all;

	if (event->type != NTSYNC_TYPE_EVENT)
		return -EINVAL;

	all = ntsync_lock_obj(dev, event);

	args.manual = event->u.event.manual;
	args.signaled = event->u.event.signaled;

	ntsync_unlock_obj(dev, event, all);

	if (copy_to_user(user_args, &args, sizeof(args)))
		return -EFAULT;
	return 0;
}

/* Takes ownership of entry, including on failure. */
static int post_iocp_entry(struct ntsync_obj *iocp, struct ntsync_iocp_entry *entry,
			   bool internal)
{
	struct ntsync_device *dev = iocp->dev;
	bool all;
	int ret = 0;

	all = ntsync_lock_obj(dev, iocp);
	if (iocp->u.iocp.shutdown) {
		ret = -ESHUTDOWN;
	} else if (!internal && atomic_read(&iocp->u.iocp.pending) >=
		   NTSYNC_IOCP_MAX_DEPTH) {
		ret = -ENOSPC;
	} else {
		entry->sequence = iocp->u.iocp.sequence++;
		list_add_tail(&entry->node, &iocp->u.iocp.queue);
		iocp->u.iocp.depth++;
		atomic_inc(&iocp->u.iocp.pending);
		dispatch_iocp_packets(dev, iocp, all);
	}
	ntsync_unlock_obj(dev, iocp, all);

	if (ret)
		kfree(entry);
	return ret;
}

static int ntsync_iocp_post(struct ntsync_obj *iocp, void __user *argp,
			    bool internal)
{
	struct ntsync_iocp_entry *entry;

	if (iocp->type != NTSYNC_TYPE_IOCP)
		return -EINVAL;

	entry = kmalloc_obj(*entry, GFP_KERNEL_ACCOUNT);
	if (!entry)
		return -ENOMEM;
	if (copy_from_user(&entry->packet, argp, sizeof(entry->packet))) {
		kfree(entry);
		return -EFAULT;
	}
	if (entry->packet.pad) {
		kfree(entry);
		return -EINVAL;
	}

	return post_iocp_entry(iocp, entry, internal);
}

static int ntsync_iocp_remove_packets(struct ntsync_obj *iocp,
				      struct ntsync_iocp_packet __user *user_packets,
				      __u32 count, __u32 __user *user_written,
				      struct ntsync_iocp_entry **assigned,
				      __u64 generation)
{
	struct ntsync_iocp_packet stack_packet;
	struct ntsync_iocp_packet *packets = &stack_packet;
	struct ntsync_iocp_entry *assigned_entry = assigned ? *assigned : NULL;
	struct ntsync_iocp_entry *entry, *next;
	struct ntsync_device *dev = iocp->dev;
	LIST_HEAD(reserved);
	__u32 i, written = 0;
	bool all;
	int ret = 0;

	if (iocp->type != NTSYNC_TYPE_IOCP)
		return -EINVAL;
	if (!count || count > NTSYNC_IOCP_MAX_REMOVE)
		return -EINVAL;

	if (count > 1) {
		packets = kcalloc(count, sizeof(*packets), GFP_KERNEL_ACCOUNT);
		if (!packets) {
			return_iocp_packet(iocp, assigned_entry);
			if (assigned)
				*assigned = NULL;
			return -ENOMEM;
		}
	}

	all = ntsync_lock_obj(dev, iocp);
	if (generation && generation != iocp->u.iocp.generation) {
		ret = -ECANCELED;
	} else if (assigned_entry) {
		if (iocp->u.iocp.shutdown) {
			/* A packet granted before shutdown may still complete. */
			packets[written++] = assigned_entry->packet;
			list_add_tail(&assigned_entry->node, &reserved);
		} else {
			/* Merge any older rollbacks before selecting this batch. */
			requeue_iocp_packet(iocp, assigned_entry);
		}
		if (assigned)
			*assigned = NULL;
	}
	if (!ret && !written && iocp->u.iocp.shutdown) {
		ret = -ECANCELED;
	} else if (!ret && !written && !iocp->u.iocp.depth) {
		ret = -EAGAIN;
	} else if (!ret && !iocp->u.iocp.shutdown && written < count) {
		__u32 queued = min(count - written, iocp->u.iocp.depth);

		i = written;
		list_for_each_entry_safe(entry, next, &iocp->u.iocp.queue, node) {
			packets[i++] = entry->packet;
			list_move_tail(&entry->node, &reserved);
			if (i == written + queued)
				break;
		}
		iocp->u.iocp.depth -= queued;
		written += queued;
	}
	ntsync_unlock_obj(dev, iocp, all);

	/* Reservations stay private while faultable userspace copies run. */
	if (!ret && copy_to_user(user_packets, packets,
				 array_size(written, sizeof(*packets))))
		ret = -EFAULT;
	if (!ret && user_written && put_user(written, user_written))
		ret = -EFAULT;

	if (ret && written) {
		all = ntsync_lock_obj(dev, iocp);
		if (!iocp->u.iocp.shutdown) {
			list_for_each_entry_safe(entry, next, &reserved, node)
				requeue_iocp_packet(iocp, entry);
			dispatch_iocp_packets(dev, iocp, all);
		} else {
			atomic_sub(written, &iocp->u.iocp.pending);
		}
		ntsync_unlock_obj(dev, iocp, all);
	} else if (written)
		atomic_sub(written, &iocp->u.iocp.pending);

	list_for_each_entry_safe(entry, next, &reserved, node)
		kfree(entry);
	if (packets != &stack_packet)
		kfree(packets);
	return ret;
}

static int ntsync_iocp_remove(struct ntsync_obj *iocp, void __user *argp)
{
	return ntsync_iocp_remove_packets(iocp, argp, 1, NULL, NULL, 0);
}

static int ntsync_iocp_read(struct ntsync_obj *iocp, void __user *argp)
{
	struct ntsync_iocp_info info;
	bool all;

	if (iocp->type != NTSYNC_TYPE_IOCP)
		return -EINVAL;

	all = ntsync_lock_obj(iocp->dev, iocp);
	info.concurrency = iocp->u.iocp.concurrency;
	info.depth = iocp->u.iocp.depth;
	ntsync_unlock_obj(iocp->dev, iocp, all);

	if (copy_to_user(argp, &info, sizeof(info)))
		return -EFAULT;
	return 0;
}

static int ntsync_iocp_shutdown(struct ntsync_obj *iocp)
{
	struct ntsync_iocp_entry *entry, *next;
	struct ntsync_device *dev = iocp->dev;
	LIST_HEAD(removed);
	bool all;

	if (iocp->type != NTSYNC_TYPE_IOCP)
		return -EINVAL;

	all = ntsync_lock_obj(dev, iocp);
	iocp->u.iocp.shutdown = true;
	list_splice_init(&iocp->u.iocp.queue, &removed);
	atomic_sub(iocp->u.iocp.depth, &iocp->u.iocp.pending);
	iocp->u.iocp.depth = 0;
	dispatch_iocp_packets(dev, iocp, all);
	ntsync_unlock_obj(dev, iocp, all);

	list_for_each_entry_safe(entry, next, &removed, node)
		kfree(entry);
	return 0;
}

static int ntsync_iocp_abandon(struct ntsync_obj *iocp, void __user *argp)
{
	struct ntsync_iocp_abandon_args args;
	struct ntsync_q_entry *entry, *next;
	struct ntsync_device *dev = iocp->dev;
	bool all;
	int ret = 0;

	if (iocp->type != NTSYNC_TYPE_IOCP)
		return -EINVAL;
	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (!args.generation)
		return -EINVAL;

	all = ntsync_lock_obj(dev, iocp);
	if (iocp->u.iocp.shutdown ||
	    args.generation != iocp->u.iocp.generation) {
		ret = -ECANCELED;
	} else {
		if (!++iocp->u.iocp.generation)
			++iocp->u.iocp.generation;
		list_for_each_entry_safe(entry, next,
					 &iocp->u.iocp.remove_waiters, node) {
			struct ntsync_q *q = entry->q;
			int signaled = -1;

			list_del_init(&entry->node);
			q->iocp_entry = NULL;
			if (atomic_try_cmpxchg(&q->signaled, &signaled, 0))
				wake_up_process(q->task);
		}
	}
	ntsync_unlock_obj(dev, iocp, all);

	return ret;
}

static void ntsync_free_obj(struct ntsync_obj *obj)
{
	if (obj->type == NTSYNC_TYPE_IOCP) {
		struct ntsync_iocp_entry *entry, *next;

		list_for_each_entry_safe(entry, next, &obj->u.iocp.queue, node) {
			list_del(&entry->node);
			kfree(entry);
		}
	}
	if (obj->type == NTSYNC_TYPE_EVENT && obj->u.event.port)
		fput(obj->u.event.port->file);
	fput(obj->dev->file);
	kfree(obj);
}

static int ntsync_obj_release(struct inode *inode, struct file *file)
{
	ntsync_free_obj(file->private_data);
	return 0;
}

static int ntsync_iocp_remove_batch(struct ntsync_obj *iocp,
				     void __user *argp);

static int ntsync_file_config(struct ntsync_obj *obj, void __user *argp);
static int ntsync_file_read(struct ntsync_obj *obj, void __user *argp);
static int ntsync_file_cancel(struct ntsync_obj *obj, void __user *argp);

static long ntsync_obj_ioctl(struct file *file, unsigned int cmd,
			     unsigned long parm)
{
	struct ntsync_obj *obj = file->private_data;
	void __user *argp = (void __user *)parm;

	switch (cmd) {
	case NTSYNC_IOC_SEM_RELEASE:
		return ntsync_sem_release(obj, argp);
	case NTSYNC_IOC_SEM_READ:
		return ntsync_sem_read(obj, argp);
	case NTSYNC_IOC_MUTEX_UNLOCK:
		return ntsync_mutex_unlock(obj, argp);
	case NTSYNC_IOC_MUTEX_KILL:
		return ntsync_mutex_kill(obj, argp);
	case NTSYNC_IOC_MUTEX_READ:
		return ntsync_mutex_read(obj, argp);
	case NTSYNC_IOC_EVENT_SET:
		return ntsync_event_change(obj, argp, true, false);
	case NTSYNC_IOC_EVENT_RESET:
		return ntsync_event_change(obj, argp, false, false);
	case NTSYNC_IOC_EVENT_PULSE:
		return ntsync_event_change(obj, argp, true, true);
	case NTSYNC_IOC_EVENT_READ:
		return ntsync_event_read(obj, argp);
	case NTSYNC_IOC_FILE_CONFIG:
		return ntsync_file_config(obj, argp);
	case NTSYNC_IOC_FILE_READ:
		return ntsync_file_read(obj, argp);
	case NTSYNC_IOC_FILE_CANCEL:
		return ntsync_file_cancel(obj, argp);
	case NTSYNC_IOC_IOCP_POST:
		return ntsync_iocp_post(obj, argp, false);
	case NTSYNC_IOC_IOCP_POST_INTERNAL:
		return ntsync_iocp_post(obj, argp, true);
	case NTSYNC_IOC_IOCP_REMOVE:
		return ntsync_iocp_remove(obj, argp);
	case NTSYNC_IOC_IOCP_READ:
		return ntsync_iocp_read(obj, argp);
	case NTSYNC_IOC_IOCP_REMOVE_BATCH:
		return ntsync_iocp_remove_batch(obj, argp);
	case NTSYNC_IOC_IOCP_SHUTDOWN:
		return ntsync_iocp_shutdown(obj);
	case NTSYNC_IOC_IOCP_ABANDON:
		return ntsync_iocp_abandon(obj, argp);
	default:
		return -ENOIOCTLCMD;
	}
}

static const struct file_operations ntsync_obj_fops = {
	.owner		= THIS_MODULE,
	.release	= ntsync_obj_release,
	.unlocked_ioctl	= ntsync_obj_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static struct ntsync_obj *ntsync_alloc_obj(struct ntsync_device *dev,
					   enum ntsync_type type)
{
	struct ntsync_obj *obj;

	obj = kzalloc_obj(*obj);
	if (!obj)
		return NULL;
	obj->type = type;
	obj->dev = dev;
	get_file(dev->file);
	spin_lock_init(&obj->lock);
	INIT_LIST_HEAD(&obj->any_waiters);
	INIT_LIST_HEAD(&obj->all_waiters);
	atomic_set(&obj->all_hint, 0);

	return obj;
}

static int ntsync_obj_get_fd(struct ntsync_obj *obj)
{
	FD_PREPARE(fdf, O_CLOEXEC,
		   anon_inode_getfile("ntsync", &ntsync_obj_fops, obj, O_RDWR));
#ifdef fd_prepare_file
	if (fdf.err)
		return fdf.err;
	obj->file = fd_prepare_file(fdf);
#else
	if (fdf->fd < 0)
		return fdf->fd;
	obj->file = fdf->file;
#endif
	return fd_publish(fdf);
}

static int ntsync_create_sem(struct ntsync_device *dev, void __user *argp)
{
	struct ntsync_sem_args args;
	struct ntsync_obj *sem;
	int fd;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;

	if (args.count > args.max)
		return -EINVAL;

	sem = ntsync_alloc_obj(dev, NTSYNC_TYPE_SEM);
	if (!sem)
		return -ENOMEM;
	sem->u.sem.count = args.count;
	sem->u.sem.max = args.max;
	fd = ntsync_obj_get_fd(sem);
	if (fd < 0)
		ntsync_free_obj(sem);

	return fd;
}

static int ntsync_create_mutex(struct ntsync_device *dev, void __user *argp)
{
	struct ntsync_mutex_args args;
	struct ntsync_obj *mutex;
	int fd;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;

	if (!args.owner != !args.count)
		return -EINVAL;

	mutex = ntsync_alloc_obj(dev, NTSYNC_TYPE_MUTEX);
	if (!mutex)
		return -ENOMEM;
	mutex->u.mutex.count = args.count;
	mutex->u.mutex.owner = args.owner;
	fd = ntsync_obj_get_fd(mutex);
	if (fd < 0)
		ntsync_free_obj(mutex);

	return fd;
}

static int ntsync_create_event(struct ntsync_device *dev, void __user *argp)
{
	struct ntsync_event_args args;
	struct ntsync_obj *event;
	int fd;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;

	event = ntsync_alloc_obj(dev, NTSYNC_TYPE_EVENT);
	if (!event)
		return -ENOMEM;
	INIT_LIST_HEAD(&event->u.event.reads);
	event->u.event.manual = args.manual;
	event->u.event.signaled = args.signaled;
	fd = ntsync_obj_get_fd(event);
	if (fd < 0)
		ntsync_free_obj(event);

	return fd;
}

static int ntsync_create_iocp(struct ntsync_device *dev, void __user *argp)
{
	struct ntsync_iocp_args args;
	struct ntsync_obj *iocp;
	int fd;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (args.version != NTSYNC_IOCP_VERSION)
		return -EINVAL;

	iocp = ntsync_alloc_obj(dev, NTSYNC_TYPE_IOCP);
	if (!iocp)
		return -ENOMEM;
	INIT_LIST_HEAD(&iocp->u.iocp.queue);
	INIT_LIST_HEAD(&iocp->u.iocp.remove_waiters);
	iocp->u.iocp.concurrency = args.concurrency;
	iocp->u.iocp.generation = NTSYNC_IOCP_INITIAL_GENERATION;
	atomic_set(&iocp->u.iocp.pending, 0);
	iocp->u.iocp.shutdown = false;
	fd = ntsync_obj_get_fd(iocp);
	if (fd < 0)
		ntsync_free_obj(iocp);

	return fd;
}

static struct ntsync_obj *get_obj(struct ntsync_device *dev, int fd)
{
	struct file *file = fget(fd);
	struct ntsync_obj *obj;

	if (!file)
		return NULL;

	if (file->f_op != &ntsync_obj_fops) {
		fput(file);
		return NULL;
	}

	obj = file->private_data;
	if (obj->dev != dev) {
		fput(file);
		return NULL;
	}

	return obj;
}

static void put_obj(struct ntsync_obj *obj)
{
	fput(obj->file);
}

/*
 * The file's manual-reset event is shared by all duplicated handles. The
 * server configures it once and can attach a port later. The event holds
 * only the port, never the issuer's data file or address space.
 */
static int ntsync_file_config(struct ntsync_obj *obj, void __user *argp)
{
	struct ntsync_obj *port = NULL;
	struct ntsync_file_config args;
	bool all;
	int ret = 0;

	if (obj->type != NTSYNC_TYPE_EVENT || !obj->u.event.manual)
		return -EINVAL;
	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (args.flags & ~(NTSYNC_FILE_SKIP_EVENT | NTSYNC_FILE_DISABLE |
			   NTSYNC_FILE_PREFER_DIRECT) ||
	    args.port < -1 || (args.port == -1 && args.key))
		return -EINVAL;

	if (args.port >= 0) {
		port = get_obj(obj->dev, args.port);
		if (!port)
			return -EBADF;
		if (port->type != NTSYNC_TYPE_IOCP) {
			put_obj(port);
			return -EINVAL;
		}
	}

	all = ntsync_lock_obj(obj->dev, obj);
	if ((obj->u.event.port && (port != obj->u.event.port || args.key != obj->u.event.key)) ||
	    (obj->u.event.nr_reads && (args.flags & NTSYNC_FILE_DISABLE))) {
		ret = -EBUSY;
	} else {
		obj->u.event.file_enabled = !(args.flags & NTSYNC_FILE_DISABLE);
		obj->u.event.skip_event = args.flags & NTSYNC_FILE_SKIP_EVENT;
		obj->u.event.prefer_direct = args.flags & NTSYNC_FILE_PREFER_DIRECT;
		if (obj->u.event.skip_event)
			obj->u.event.signaled = false;
		if (!obj->u.event.port && port) {
			obj->u.event.key = args.key;
			obj->u.event.port = port;
			port = NULL;
		}
	}
	ntsync_unlock_obj(obj->dev, obj, all);
	if (port)
		put_obj(port);
	return ret;
}

struct ntsync_read_drain {
	struct completion done;
	unsigned int pending;
};

struct ntsync_read_job {
	struct work_struct work;
	struct list_head link;
	struct ntsync_file_read args;
	struct ntsync_obj *file_event;
	struct ntsync_obj *event;
	struct ntsync_iocp_entry *entry;
	struct file *file;
	struct mm_struct *mm;
	const struct cred *cred;
	struct pid *owner;
	struct ntsync_read_drain *drain;
	bool prefer_direct;
	bool canceled;
	bool finishing;
};

#define NT_STATUS_CANCELLED		0xc0000120
#define NT_STATUS_ACCESS_VIOLATION	0xc0000005

static __u32 read_status(ssize_t ret)
{
	if (ret > 0)
		return 0;
	switch (ret) {
	case 0:		return 0xc0000011; /* STATUS_END_OF_FILE */
	case -EFAULT:	return NT_STATUS_ACCESS_VIOLATION;
	case -EIO:	return 0xc00000a3; /* STATUS_DEVICE_NOT_READY */
	case -ENXIO:	return 0xc000000e; /* STATUS_NO_SUCH_DEVICE */
	case -EAGAIN:	return 0xc0000043; /* STATUS_SHARING_VIOLATION */
	case -EINVAL:
	case -EOVERFLOW: return 0xc000000d; /* STATUS_INVALID_PARAMETER */
	case -ENOMEM:	return 0xc0000017; /* STATUS_NO_MEMORY */
	case -EACCES:
	case -EPERM:	return 0xc0000022; /* STATUS_ACCESS_DENIED */
	case -ENOSPC:	return 0xc000007f; /* STATUS_DISK_FULL */
	case -ECANCELED: return NT_STATUS_CANCELLED;
	default:	return 0xc0000185; /* STATUS_IO_DEVICE_ERROR */
	}
}

static bool store_read_bytes(const struct ntsync_file_read *args, __u32 bytes)
{
	void __user *iosb = u64_to_user_ptr(args->iosb);

	if (args->flags & NTSYNC_READ_IOSB32)
		return !put_user(bytes, (__u32 __user *)iosb + 1);
	return !put_user(bytes, (__u64 __user *)iosb + 1);
}

/* Pin only the status word. An unaligned word can cross a page boundary. */
static int pin_read_status(__u32 __user *iosb, struct page **pages)
{
	int nr = offset_in_page(iosb) > PAGE_SIZE - sizeof(*iosb) ? 2 : 1;
	int pinned;

	pinned = pin_user_pages_fast((unsigned long)iosb, nr, FOLL_WRITE, pages);
	if (pinned == nr)
		return nr;
	if (pinned > 0)
		unpin_user_pages(pages, pinned);
	return 0;
}

static void store_pinned_status(struct page **pages, size_t offset, __u32 status)
{
	size_t first = min(sizeof(status), PAGE_SIZE - offset);
	void *addr;

	if (IS_ALIGNED(offset, sizeof(status))) {
		addr = kmap_local_page(pages[0]);
		WRITE_ONCE(*(__u32 *)(addr + offset), status);
		flush_dcache_page(pages[0]);
		kunmap_local(addr);
		return;
	}

	memcpy_to_page(pages[0], offset, (char *)&status, first);
	if (first < sizeof(status))
		memcpy_to_page(pages[1], 0, (char *)&status + first, sizeof(status) - first);
}

static ssize_t ntsync_do_read(struct ntsync_read_job *job)
{
	const struct ntsync_file_read *args = &job->args;
	void __user *buffer = u64_to_user_ptr(args->buffer);
	struct file *file = job->file;
	loff_t pos = args->offset;
	struct iov_iter iter;

	iov_iter_ubuf(&iter, ITER_DEST, buffer, args->length);
	if (job->prefer_direct && (file->f_mode & FMODE_CAN_ODIRECT) &&
	    !(file->f_flags & O_DIRECT)) {
		struct kiocb iocb;
		ssize_t ret;

		/*
		 * Keep the shared file description unchanged. A filesystem may
		 * require stricter alignment than the guest volume reports.
		 */
		init_sync_kiocb(&iocb, file);
		iocb.ki_pos = pos;
		iocb.ki_flags |= IOCB_DIRECT;
		ret = vfs_iocb_iter_read(file, &iocb, &iter);
		if ((ret != -EINVAL && ret != -EOPNOTSUPP) || READ_ONCE(job->canceled))
			return ret;

		iov_iter_ubuf(&iter, ITER_DEST, buffer, args->length);
	}
	return vfs_iter_read(file, &iter, &pos, 0);
}

/*
 * A caller polling the status can submit another read before we wake it.
 * Publish the status and signal under the lock that protects the reset.
 */
static struct ntsync_obj *ntsync_finish_read(struct ntsync_read_job *job, bool write_iosb,
					     __u32 *status, __u32 *bytes)
{
	struct ntsync_obj *file = job->file_event, *event = job->event ?: file;
	__u32 __user *iosb = u64_to_user_ptr(job->args.iosb);
	bool all, retried = false;
	struct ntsync_obj *port;
	struct page *pages[2];
	int err, pinned = 0;

	if (write_iosb && !store_read_bytes(&job->args, *bytes)) {
		*status = NT_STATUS_ACCESS_VIOLATION;
		*bytes = 0;
		write_iosb = false;
	}

	for (;;) {
		all = ntsync_lock_obj(file->dev, file);
		port = file->u.event.port;
		if (job->event) {
			ntsync_unlock_obj(file->dev, file, all);
			all = ntsync_lock_obj(event->dev, event);
		}
		if (!write_iosb)
			break;

		/* Publish the byte count and data before the status. */
		smp_wmb();
		if (pinned) {
			store_pinned_status(pages, offset_in_page(iosb), *status);
			break;
		}

		pagefault_disable();
		err = put_user(*status, iosb);
		pagefault_enable();
		if (likely(!err))
			break;

		ntsync_unlock_obj(event->dev, event, all);
		/* The page may be write-protected again after a successful fault-in. */
		if (!retried) {
			retried = true;
			if (!fault_in_safe_writeable((char __user *)iosb, sizeof(*iosb)))
				continue;
		} else {
			pinned = pin_read_status(iosb, pages);
			if (pinned)
				continue;
		}
		*status = NT_STATUS_ACCESS_VIOLATION;
		*bytes = 0;
		write_iosb = false;
	}

	if (job->event || !event->u.event.skip_event)
		set_event_locked(event, all);
	ntsync_unlock_obj(event->dev, event, all);
	if (pinned)
		unpin_user_pages_dirty_lock(pages, pinned, true);
	return port;
}

static void ntsync_read_work(struct work_struct *work)
{
	struct ntsync_read_job *job = container_of(work, struct ntsync_read_job, work);
	struct ntsync_obj *obj = job->file_event, *port;
	struct ntsync_file_read *args = &job->args;
	struct mm_struct *mm = job->mm;
	const struct cred *old = NULL;
	bool all, live;
	__u32 status, bytes;
	ssize_t ret = -ECANCELED;

	live = mmget_not_zero(mm);
	if (live) {
		old = override_creds(job->cred);
		kthread_use_mm(mm);
		if (!READ_ONCE(job->canceled))
			ret = ntsync_do_read(job);
	}

	/*
	 * Cancel can only change the result before this point. Never expose
	 * a reusable buffer while the VFS can still write to it.
	 */
	all = ntsync_lock_obj(obj->dev, obj);
	job->finishing = true;
	if (job->canceled)
		ret = -ECANCELED;
	ntsync_unlock_obj(obj->dev, obj, all);

	status = read_status(ret);
	bytes = ret > 0 ? ret : 0;
	port = ntsync_finish_read(job, live, &status, &bytes);
	if (live) {
		kthread_unuse_mm(mm);
		revert_creds(old);
		mmput_async(mm);
	}
	put_cred(job->cred);
	fput(job->file);

	if (job->event)
		put_obj(job->event);
	if (port && job->entry) {
		job->entry->packet.key = obj->u.event.key;
		job->entry->packet.value = args->value;
		job->entry->packet.status = status;
		job->entry->packet.information = bytes;
		post_iocp_entry(port, job->entry, true);
	} else {
		kfree(job->entry);
	}

	/* Keep the job visible until the result and all notifications have
	 * been delivered, even when cancellation can no longer change it.
	 */
	all = ntsync_lock_obj(obj->dev, obj);
	list_del(&job->link);
	obj->u.event.nr_reads--;
	if (job->drain && !--job->drain->pending)
		complete(&job->drain->done);
	ntsync_unlock_obj(obj->dev, obj, all);

	mmdrop(mm);
	put_pid(job->owner);
	put_obj(obj);
	kfree(job);
}

static bool ensure_read_queue(struct ntsync_device *dev)
{
	/* Pair with publication below. The device outlives every read. */
	if (smp_load_acquire(&dev->read_wq))
		return true;

	guard(mutex)(&dev->read_lock);
	if (!dev->read_wq)
		/* Publish a fully initialized queue to concurrent submitters. */
		smp_store_release(&dev->read_wq, alloc_workqueue("ntsync-read", WQ_UNBOUND, 0));
	return !!dev->read_wq;
}

static int ntsync_file_read(struct ntsync_obj *obj, void __user *argp)
{
	struct ntsync_file_read args;
	struct ntsync_read_job *job;
	struct ntsync_obj *event = NULL;
	struct file *file;
	struct inode *inode;
	bool all;
	int ret;

	if (obj->type != NTSYNC_TYPE_EVENT || !obj->u.event.manual)
		return -EINVAL;
	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (args.flags & ~NTSYNC_READ_IOSB32 || !args.length || args.length > MAX_RW_COUNT ||
	    args.offset > S64_MAX - args.length || args.event < -1)
		return -EINVAL;
	if (!current->mm || !args.buffer || !args.iosb ||
	    !access_ok(u64_to_user_ptr(args.buffer), args.length) ||
	    !access_ok(u64_to_user_ptr(args.iosb), args.flags & NTSYNC_READ_IOSB32 ? 8 : 16))
		return -EFAULT;

	file = fget(args.fd);
	if (!file)
		return -EBADF;
	inode = file_inode(file);
	ret = -EOPNOTSUPP;
	/*
	 * Only positioned reads of regular storage files. Keep devices,
	 * procfs, FUSE and network files on the caller's path.
	 */
	if (!S_ISREG(inode->i_mode) || !(file->f_mode & FMODE_PREAD) ||
	    !(file->f_mode & FMODE_READ) || !(file->f_mode & FMODE_CAN_READ) ||
	    !file->f_op->read_iter ||
	    inode->i_sb->s_magic == FUSE_SUPER_MAGIC ||
	    (!(inode->i_sb->s_type->fs_flags & FS_REQUIRES_DEV) &&
	     inode->i_sb->s_magic != TMPFS_MAGIC))
		goto out_file;

	if (args.event >= 0) {
		ret = -EBADF;
		event = get_obj(obj->dev, args.event);
		if (!event)
			goto out_file;
		ret = -EINVAL;
		if (event->type != NTSYNC_TYPE_EVENT || event == obj)
			goto out_event;
	}

	ret = -ENOMEM;
	if (!ensure_read_queue(obj->dev))
		goto out_event;
	job = kzalloc_obj(*job, GFP_KERNEL_ACCOUNT);
	if (!job)
		goto out_event;
	/*
	 * A port may be attached while a read is in flight. Reserve the
	 * packet before accepting, even for a currently unassociated file.
	 */
	if (args.value) {
		job->entry = kzalloc_obj(*job->entry, GFP_KERNEL_ACCOUNT);
		if (!job->entry)
			goto out_job;
	}
	job->file = file;
	job->event = event;
	job->file_event = obj;
	job->args = args;
	job->mm = current->mm;
	job->owner = task_pid(current);
	INIT_WORK(&job->work, ntsync_read_work);

	all = ntsync_lock_obj(obj->dev, obj);
	if (!obj->u.event.file_enabled || obj->u.event.nr_reads >= NTSYNC_MAX_FILE_READS) {
		ret = obj->u.event.file_enabled ? -EAGAIN : -EOPNOTSUPP;
		ntsync_unlock_obj(obj->dev, obj, all);
		kfree(job->entry);
		goto out_job;
	}
	job->prefer_direct = obj->u.event.prefer_direct;
	obj->u.event.nr_reads++;
	list_add_tail(&job->link, &obj->u.event.reads);
	if (!event && !obj->u.event.skip_event)
		obj->u.event.signaled = false;
	ntsync_unlock_obj(obj->dev, obj, all);

	get_file(obj->file);
	get_pid(job->owner);
	mmgrab(job->mm);
	job->cred = get_current_cred();
	if (event)
		change_event(event, false, false);
	queue_work(obj->dev->read_wq, &job->work);
	return 0;

out_job:
	kfree(job);
out_event:
	if (event)
		put_obj(event);
out_file:
	fput(file);
	return ret;
}

static int ntsync_file_cancel(struct ntsync_obj *obj, void __user *argp)
{
	struct ntsync_file_cancel args;
	struct ntsync_read_drain drain;
	struct ntsync_read_job *job;
	bool all, wait, matched = false;
	int ret = -ENOENT;

	if (obj->type != NTSYNC_TYPE_EVENT || !obj->u.event.manual)
		return -EINVAL;
	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (args.flags & ~(NTSYNC_CANCEL_THREAD | NTSYNC_CANCEL_WAIT) || args.pad)
		return -EINVAL;

	wait = args.flags & NTSYNC_CANCEL_WAIT;
	if (wait) {
		if (!(args.flags & NTSYNC_CANCEL_THREAD))
			return -EINVAL;
		init_completion(&drain.done);
		drain.pending = 0;
	}

	all = ntsync_lock_obj(obj->dev, obj);
	list_for_each_entry(job, &obj->u.event.reads, link) {
		if (job->mm != current->mm ||
		    ((args.flags & NTSYNC_CANCEL_THREAD) && job->owner != task_pid(current)) ||
		    (args.iosb && args.iosb != job->args.iosb))
			continue;

		/* Only the issuing thread can wait, so a job has at most one
		 * waiter. Include reads already canceled by another caller.
		 */
		if (wait) {
			job->drain = &drain;
			drain.pending++;
			matched = true;
		}
		if (job->canceled || job->finishing)
			continue;
		WRITE_ONCE(job->canceled, true);
		ret = 0;
	}
	ntsync_unlock_obj(obj->dev, obj, all);
	if (!wait)
		return ret;
	if (!matched || !wait_for_completion_killable(&drain.done))
		return 0;

	/* Remove every remaining reference to the stack before returning. */
	all = ntsync_lock_obj(obj->dev, obj);
	list_for_each_entry(job, &obj->u.event.reads, link)
		if (job->drain == &drain)
			job->drain = NULL;
	ntsync_unlock_obj(obj->dev, obj, all);
	return -EINTR;
}

static int ntsync_schedule(const struct ntsync_q *q, const struct ntsync_wait_args *args)
{
	ktime_t timeout = ns_to_ktime(args->timeout);
	clockid_t clock = CLOCK_MONOTONIC;
	ktime_t *timeout_ptr;
	int ret = 0;

	timeout_ptr = (args->timeout == U64_MAX ? NULL : &timeout);

	if (args->flags & NTSYNC_WAIT_REALTIME)
		clock = CLOCK_REALTIME;
	else
		timeout = timens_ktime_to_host(clock, timeout);

	do {
		if (signal_pending(current)) {
			ret = -ERESTARTSYS;
			break;
		}

		set_current_state(TASK_INTERRUPTIBLE);
		if (atomic_read(&q->signaled) != -1) {
			ret = 0;
			break;
		}
		ret = schedule_hrtimeout_range_clock(timeout_ptr, 0, HRTIMER_MODE_ABS, clock);
	} while (ret < 0);
	__set_current_state(TASK_RUNNING);

	return ret;
}

static int ntsync_iocp_wait(struct ntsync_obj *iocp,
			    struct ntsync_obj *alert,
			    const struct ntsync_iocp_remove_args *args,
			    struct ntsync_iocp_entry **packet)
{
	struct ntsync_wait_args wait_args = {
		.timeout = args->timeout,
		.flags = args->flags,
	};
	struct ntsync_device *dev = iocp->dev;
	struct ntsync_q *q;
	__u32 count = alert ? 2 : 1;
	int signaled, ret;
	bool all;

	q = kmalloc_flex(*q, entries, count);
	if (!q)
		return -ENOMEM;

	q->task = current;
	q->owner = 0;
	atomic_set(&q->signaled, -1);
	q->all = false;
	q->ownerdead = false;
	q->count = count;
	q->iocp_entry = NULL;
	q->entries[0].q = q;
	q->entries[0].obj = iocp;
	q->entries[0].index = 0;
	if (alert) {
		q->entries[1].q = q;
		q->entries[1].obj = alert;
		q->entries[1].index = 1;
	}

	INIT_LIST_HEAD(&q->entries[0].node);
	all = ntsync_lock_obj(dev, iocp);
	if (iocp->u.iocp.shutdown ||
	    args->generation != iocp->u.iocp.generation) {
		ntsync_unlock_obj(dev, iocp, all);
		kfree(q);
		return -ECANCELED;
	}
	/* Wine completion ports wake the most recently associated remover. */
	list_add(&q->entries[0].node, &iocp->u.iocp.remove_waiters);
	dispatch_iocp_packets(dev, iocp, all);
	ntsync_unlock_obj(dev, iocp, all);

	if (alert) {
		INIT_LIST_HEAD(&q->entries[1].node);
		all = ntsync_lock_obj(dev, alert);
		list_add_tail(&q->entries[1].node, &alert->any_waiters);
		if (atomic_read(&q->signaled) == -1)
			try_wake_any_event(alert);
		ntsync_unlock_obj(dev, alert, all);
	}

	ret = ntsync_schedule(q, &wait_args);

	all = ntsync_lock_obj(dev, iocp);
	if (!list_empty(&q->entries[0].node))
		list_del_init(&q->entries[0].node);
	*packet = q->iocp_entry;
	ntsync_unlock_obj(dev, iocp, all);

	if (alert)
		unqueue_any_waiter(dev, &q->entries[1]);

	/* An alert can still win until both waiters have been unqueued. */
	signaled = atomic_read(&q->signaled);
	if (signaled != -1)
		ret = signaled;
	else if (!ret)
		ret = -ETIMEDOUT;

	kfree(q);
	return ret;
}

static int ntsync_iocp_remove_batch(struct ntsync_obj *iocp,
				     void __user *argp)
{
	struct ntsync_iocp_remove_args __user *user_args = argp;
	struct ntsync_iocp_remove_args args;
	struct ntsync_iocp_entry *assigned = NULL;
	struct ntsync_obj *alert = NULL;
	int ret;

	if (iocp->type != NTSYNC_TYPE_IOCP)
		return -EINVAL;
	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;
	if (!args.count || args.count > NTSYNC_IOCP_MAX_REMOVE ||
	    (args.flags & ~NTSYNC_WAIT_REALTIME))
		return -EINVAL;
	if (!args.generation) {
		bool all = ntsync_lock_obj(iocp->dev, iocp);

		args.generation = iocp->u.iocp.generation;
		ntsync_unlock_obj(iocp->dev, iocp, all);
	}

	if (args.alert) {
		alert = get_obj(iocp->dev, args.alert);
		if (!alert || alert->type != NTSYNC_TYPE_EVENT) {
			if (alert)
				put_obj(alert);
			return -EINVAL;
		}
	}

	if (put_user(0, &user_args->written)) {
		ret = -EFAULT;
		goto out;
	}

	for (;;) {
		ret = ntsync_iocp_remove_packets(iocp,
				u64_to_user_ptr(args.packets), args.count,
				&user_args->written, &assigned,
				args.generation);
		if (ret != -EAGAIN)
			break;

		ret = ntsync_iocp_wait(iocp, alert, &args, &assigned);
		if (ret < 0)
			break;
		if (ret == 1) {
			ret = 0;
			break;
		}
	}

out:
	return_iocp_packet(iocp, assigned);
	if (alert)
		put_obj(alert);
	return ret;
}

/*
 * Allocate and initialize the ntsync_q structure, but do not queue us yet.
 */
static int setup_wait(struct ntsync_device *dev,
		      const struct ntsync_wait_args *args, bool all,
		      struct ntsync_q **ret_q)
{
	int fds[NTSYNC_MAX_WAIT_COUNT + 1];
	const __u32 count = args->count;
	size_t size = array_size(count, sizeof(fds[0]));
	struct ntsync_q *q;
	__u32 total_count;
	__u32 i, j;

	if (args->pad || (args->flags & ~NTSYNC_WAIT_REALTIME))
		return -EINVAL;

	if (!args->owner)
		return -EINVAL;

	if (size >= sizeof(fds))
		return -EINVAL;

	total_count = count;
	if (args->alert)
		total_count++;

	if (copy_from_user(fds, u64_to_user_ptr(args->objs), size))
		return -EFAULT;
	if (args->alert)
		fds[count] = args->alert;

	q = kmalloc_flex(*q, entries, total_count);
	if (!q)
		return -ENOMEM;
	q->task = current;
	q->owner = args->owner;
	atomic_set(&q->signaled, -1);
	q->all = all;
	q->ownerdead = false;
	q->count = count;
	q->iocp_entry = NULL;

	for (i = 0; i < total_count; i++) {
		struct ntsync_q_entry *entry = &q->entries[i];
		struct ntsync_obj *obj = get_obj(dev, fds[i]);

		if (!obj)
			goto err;

		if (all) {
			/* Check that the objects are all distinct. */
			for (j = 0; j < i; j++) {
				if (obj == q->entries[j].obj) {
					put_obj(obj);
					goto err;
				}
			}
		}

		entry->obj = obj;
		entry->q = q;
		entry->index = i;
	}

	*ret_q = q;
	return 0;

err:
	for (j = 0; j < i; j++)
		put_obj(q->entries[j].obj);
	kfree(q);
	return -EINVAL;
}

static void try_wake_any_obj(struct ntsync_obj *obj)
{
	switch (obj->type) {
	case NTSYNC_TYPE_SEM:
		try_wake_any_sem(obj, NULL);
		break;
	case NTSYNC_TYPE_MUTEX:
		try_wake_any_mutex(obj);
		break;
	case NTSYNC_TYPE_EVENT:
		try_wake_any_event(obj);
		break;
	case NTSYNC_TYPE_IOCP:
		try_wake_any_iocp(obj);
		break;
	}
}

static void ntsync_queue_multiple(struct ntsync_device *dev, struct ntsync_q *q,
				  __u32 total_count)
{
	bool all;
	__u32 i;

	for (i = 0; i < total_count; i++) {
		struct ntsync_q_entry *entry = &q->entries[i];
		struct ntsync_obj *obj = entry->obj;

		all = ntsync_lock_obj(dev, obj);
		list_add_tail(&entry->node, &obj->any_waiters);
		ntsync_unlock_obj(dev, obj, all);
	}

	/* Normal objects take precedence over the alert, which is last. */
	for (i = 0; i < total_count; i++) {
		struct ntsync_obj *obj = q->entries[i].obj;

		if (atomic_read(&q->signaled) != -1)
			break;

		all = ntsync_lock_obj(dev, obj);
		try_wake_any_obj(obj);
		ntsync_unlock_obj(dev, obj, all);
	}
}

static int ntsync_wait_any(struct ntsync_device *dev, void __user *argp)
{
	struct ntsync_wait_args args;
	__u32 i, total_count;
	struct ntsync_q *q;
	int signaled;
	int ret;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;

	ret = setup_wait(dev, &args, false, &q);
	if (ret < 0)
		return ret;

	total_count = args.count;
	if (args.alert)
		total_count++;

	if (total_count == 1) {
		struct ntsync_q_entry *entry = &q->entries[0];
		struct ntsync_obj *obj = entry->obj;
		bool all = ntsync_lock_obj(dev, obj);

		/* Keep older waiters first, even if the object is already signaled. */
		list_add_tail(&entry->node, &obj->any_waiters);
		try_wake_any_obj(obj);
		signaled = atomic_read(&q->signaled);
		ntsync_unlock_obj(dev, obj, all);

		if (signaled != -1) {
			put_obj(obj);
			goto done;
		}
	} else {
		ntsync_queue_multiple(dev, q, total_count);
	}

	ret = ntsync_schedule(q, &args);

	/* and finally, unqueue */

	for (i = 0; i < total_count; i++) {
		struct ntsync_q_entry *entry = &q->entries[i];

		unqueue_any_waiter(dev, entry);
		put_obj(entry->obj);
	}

	signaled = atomic_read(&q->signaled);
done:
	if (signaled != -1) {
		struct ntsync_wait_args __user *user_args = argp;

		/* even if we caught a signal, we need to communicate success */
		ret = q->ownerdead ? -EOWNERDEAD : 0;

		if (put_user(signaled, &user_args->index))
			ret = -EFAULT;
	} else if (!ret) {
		ret = -ETIMEDOUT;
	}

	kfree(q);
	return ret;
}

static int ntsync_wait_all(struct ntsync_device *dev, void __user *argp)
{
	struct ntsync_wait_args args;
	struct ntsync_q *q;
	int signaled;
	__u32 i;
	int ret;

	if (copy_from_user(&args, argp, sizeof(args)))
		return -EFAULT;

	ret = setup_wait(dev, &args, true, &q);
	if (ret < 0)
		return ret;

	/* queue ourselves */

	mutex_lock(&dev->wait_all_lock);

	for (i = 0; i < args.count; i++) {
		struct ntsync_q_entry *entry = &q->entries[i];
		struct ntsync_obj *obj = entry->obj;

		atomic_inc(&obj->all_hint);

		/*
		 * obj->all_waiters is protected by dev->wait_all_lock rather
		 * than obj->lock, so there is no need to acquire obj->lock
		 * here.
		 */
		list_add_tail(&entry->node, &obj->all_waiters);
	}
	if (args.alert) {
		struct ntsync_q_entry *entry = &q->entries[args.count];
		struct ntsync_obj *obj = entry->obj;

		dev_lock_obj(dev, obj);
		list_add_tail(&entry->node, &obj->any_waiters);
		dev_unlock_obj(dev, obj);
	}

	/* check if we are already signaled */

	try_wake_all(dev, q, NULL);

	mutex_unlock(&dev->wait_all_lock);

	/*
	 * Check if the alert event is signaled, making sure to do so only
	 * after checking if the other objects are signaled.
	 */

	if (args.alert) {
		struct ntsync_obj *obj = q->entries[args.count].obj;

		if (atomic_read(&q->signaled) == -1) {
			bool all = ntsync_lock_obj(dev, obj);
			try_wake_any_obj(obj);
			ntsync_unlock_obj(dev, obj, all);
		}
	}

	/* sleep */

	ret = ntsync_schedule(q, &args);

	/* and finally, unqueue */

	mutex_lock(&dev->wait_all_lock);

	for (i = 0; i < args.count; i++) {
		struct ntsync_q_entry *entry = &q->entries[i];
		struct ntsync_obj *obj = entry->obj;

		/*
		 * obj->all_waiters is protected by dev->wait_all_lock rather
		 * than obj->lock, so there is no need to acquire it here.
		 */
		list_del(&entry->node);

		atomic_dec(&obj->all_hint);

		put_obj(obj);
	}

	mutex_unlock(&dev->wait_all_lock);

	if (args.alert) {
		struct ntsync_q_entry *entry = &q->entries[args.count];

		unqueue_any_waiter(dev, entry);
		put_obj(entry->obj);
	}

	signaled = atomic_read(&q->signaled);
	if (signaled != -1) {
		struct ntsync_wait_args __user *user_args = argp;

		/* even if we caught a signal, we need to communicate success */
		ret = q->ownerdead ? -EOWNERDEAD : 0;

		if (put_user(signaled, &user_args->index))
			ret = -EFAULT;
	} else if (!ret) {
		ret = -ETIMEDOUT;
	}

	kfree(q);
	return ret;
}

static int ntsync_char_open(struct inode *inode, struct file *file)
{
	struct ntsync_device *dev;

	dev = kzalloc_obj(*dev);
	if (!dev)
		return -ENOMEM;

	mutex_init(&dev->wait_all_lock);
	mutex_init(&dev->read_lock);

	file->private_data = dev;
	dev->file = file;
	return nonseekable_open(inode, file);
}

static int ntsync_char_release(struct inode *inode, struct file *file)
{
	struct ntsync_device *dev = file->private_data;

	if (dev->read_wq)
		destroy_workqueue(dev->read_wq);
	kfree(dev);

	return 0;
}

static long ntsync_char_ioctl(struct file *file, unsigned int cmd,
			      unsigned long parm)
{
	struct ntsync_device *dev = file->private_data;
	void __user *argp = (void __user *)parm;

	switch (cmd) {
	case NTSYNC_IOC_CREATE_EVENT:
		return ntsync_create_event(dev, argp);
	case NTSYNC_IOC_CREATE_MUTEX:
		return ntsync_create_mutex(dev, argp);
	case NTSYNC_IOC_CREATE_SEM:
		return ntsync_create_sem(dev, argp);
	case NTSYNC_IOC_CREATE_IOCP:
		return ntsync_create_iocp(dev, argp);
	case NTSYNC_IOC_WAIT_ALL:
		return ntsync_wait_all(dev, argp);
	case NTSYNC_IOC_WAIT_ANY:
		return ntsync_wait_any(dev, argp);
	default:
		return -ENOIOCTLCMD;
	}
}

static const struct file_operations ntsync_fops = {
	.owner		= THIS_MODULE,
	.open		= ntsync_char_open,
	.release	= ntsync_char_release,
	.unlocked_ioctl	= ntsync_char_ioctl,
	.compat_ioctl	= compat_ptr_ioctl,
};

static struct miscdevice ntsync_misc = {
	.minor		= MISC_DYNAMIC_MINOR,
	.name		= NTSYNC_NAME,
	.fops		= &ntsync_fops,
	.mode		= 0666,
};

module_misc_device(ntsync_misc);

MODULE_AUTHOR("Elizabeth Figura <zfigura@codeweavers.com>");
MODULE_DESCRIPTION("Kernel driver for NT synchronization primitives");
MODULE_VERSION("1.0.0");
MODULE_LICENSE("GPL");
