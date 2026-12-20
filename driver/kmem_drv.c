// SPDX-License-Identifier: GPL-2.0
/*
 * kmem_drv.c - Thin kernel-mode memory R/W & ptrace-less ARM64 HW watchpoint driver
 *              for KMem Toolkit on GKI 5.10 (RMX3708 / Android 16).
 */

#include <asm/cpufeature.h>
#include <asm/hw_breakpoint.h>
#include <asm/ptrace.h>
#include <asm/sysreg.h>
#include <linux/atomic.h>
#include <linux/compat.h>
#include <linux/fs.h>
#include <linux/hw_breakpoint.h>
#include <linux/init.h>
#include <linux/irq_work.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/perf_event.h>
#include <linux/pid.h>
#include <linux/rcupdate.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#include "kmem_drv.h"

#define KMEM_RW_CHUNK_SIZE (256U * 1024U)
#define KMEM_EVT_RING_SIZE 512U

typedef unsigned long (*kallsyms_lookup_fn)(const char *name);

struct kmem_wp_entry {
	struct perf_event *bp;
	struct task_struct *task;
};

struct kmem_wp_slot {
	bool active;
	u32 pid;
	s32 tid;
	u32 bptype;
	u32 bpsize;
	u64 req_addr;
	u64 aligned_addr;
	u32 count;
	struct kmem_wp_entry entries[KMEM_DRV_MAX_WP_THREADS];
};

static perf_overflow_handler_t g_perf_event_output_forward;
static u32 g_num_brps = 4;
static u32 g_num_wrps = 4;
static bool g_has_step_fix;

static DEFINE_MUTEX(g_wp_lock);
static struct kmem_wp_slot g_slots[KMEM_DRV_MAX_WP_SLOTS];

static DEFINE_RAW_SPINLOCK(g_evt_lock);
static struct kmem_wp_event g_evt_ring[KMEM_EVT_RING_SIZE];
static u32 g_evt_head;
static u32 g_evt_tail;
static u32 g_evt_count;
static atomic_t g_evt_dropped = ATOMIC_INIT(0);
static DECLARE_WAIT_QUEUE_HEAD(g_evt_wq);

static void kmem_evt_irq_fn(struct irq_work *work)
{
	wake_up_interruptible(&g_evt_wq);
}

static DEFINE_IRQ_WORK(g_evt_irq_work, kmem_evt_irq_fn);

static inline u64 kmem_untag_addr(u64 addr)
{
	return addr & 0x00FFFFFFFFFFFFFFULL;
}

static __nocfi void kmem_resolve_symbols(void)
{
	struct kprobe kp;
	kallsyms_lookup_fn lookup_fn = NULL;
	unsigned long addr = 0;
	int ret;

	memset(&kp, 0, sizeof(kp));
	kp.symbol_name = "kallsyms_lookup_name";
	ret = register_kprobe(&kp);
	if (ret < 0) {
		pr_warn("kmem_drv: register_kprobe(kallsyms_lookup_name) failed: %d\n", ret);
		return;
	}
	lookup_fn = (kallsyms_lookup_fn)kp.addr;
	unregister_kprobe(&kp);

	if (!lookup_fn) {
		pr_warn("kmem_drv: kallsyms_lookup_name addr is NULL\n");
		return;
	}

	addr = lookup_fn("perf_event_output_forward.cfi_jt");
	if (!addr)
		addr = lookup_fn("perf_event_output_forward");
	if (addr) {
		g_perf_event_output_forward = (perf_overflow_handler_t)addr;
		g_has_step_fix = true;
	} else {
		pr_warn("kmem_drv: perf_event_output_forward not found; watchpoints disabled\n");
	}
}

static struct task_struct *kmem_get_task_by_pid(u32 pid_nr)
{
	struct pid *pid_struct;
	struct task_struct *tsk;

	if (pid_nr == 0)
		return NULL;

	pid_struct = find_get_pid((pid_t)pid_nr);
	if (!pid_struct)
		return NULL;

	tsk = get_pid_task(pid_struct, PIDTYPE_PID);
	put_pid(pid_struct);
	return tsk;
}

static ssize_t kmem_rw_single(struct task_struct *tsk, u64 addr, void __user *ubuf,
			      u32 len, bool is_write, void *kbuf, u32 kbuf_cap)
{
	u64 target = kmem_untag_addr(addr);
	u32 done = 0;
	unsigned int gup_flags = is_write ? (FOLL_WRITE | FOLL_FORCE) : FOLL_FORCE;

	if (!tsk || len == 0)
		return 0;

	while (done < len) {
		u32 chunk = min_t(u32, kbuf_cap, len - done);
		int ret;

		if (is_write) {
			if (copy_from_user(kbuf, (const void __user *)((uintptr_t)ubuf + done), chunk))
				return done ? (ssize_t)done : -EFAULT;
		}

		ret = access_process_vm(tsk, (unsigned long)(target + done), kbuf, (int)chunk, gup_flags);
		if (ret <= 0)
			return done ? (ssize_t)done : (ret < 0 ? ret : -EFAULT);

		if (!is_write) {
			if (copy_to_user((void __user *)((uintptr_t)ubuf + done), kbuf, (size_t)ret))
				return done ? (ssize_t)done : -EFAULT;
		}

		done += (u32)ret;
		if ((u32)ret < chunk)
			break;
	}

	return (ssize_t)done;
}

static long kmem_ioctl_rw(unsigned long arg, bool is_write)
{
	struct kmem_rw_req req;
	struct task_struct *tsk;
	void *kbuf;
	u32 kbuf_cap;
	ssize_t done;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	if (req.len == 0) {
		req.bytes_done = 0;
		return copy_to_user((void __user *)arg, &req, sizeof(req)) ? -EFAULT : 0;
	}
	if (req.len > KMEM_DRV_MAX_RW)
		return -EINVAL;

	tsk = kmem_get_task_by_pid(req.pid);
	if (!tsk)
		return -ESRCH;

	kbuf_cap = min_t(u32, req.len, KMEM_RW_CHUNK_SIZE);
	kbuf = kvmalloc(kbuf_cap, GFP_KERNEL);
	if (!kbuf) {
		put_task_struct(tsk);
		return -ENOMEM;
	}

	done = kmem_rw_single(tsk, req.addr, (void __user *)(uintptr_t)req.buf_ptr,
			      req.len, is_write, kbuf, kbuf_cap);

	kvfree(kbuf);
	put_task_struct(tsk);

	if (done < 0)
		return done;

	req.bytes_done = (__s32)done;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;

	return 0;
}

static long kmem_ioctl_batch_rw(unsigned long arg)
{
	struct kmem_batch_req req;
	struct kmem_batch_op *ops;
	struct task_struct *tsk;
	void *kbuf;
	u32 i;
	u32 total_ok = 0;
	bool is_write;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	if (req.count == 0) {
		req.total_ok = 0;
		return copy_to_user((void __user *)arg, &req, sizeof(req)) ? -EFAULT : 0;
	}
	if (req.count > KMEM_DRV_MAX_BATCH)
		return -EINVAL;

	tsk = kmem_get_task_by_pid(req.pid);
	if (!tsk)
		return -ESRCH;

	ops = kvmalloc_array(req.count, sizeof(*ops), GFP_KERNEL);
	if (!ops) {
		put_task_struct(tsk);
		return -ENOMEM;
	}

	if (copy_from_user(ops, (void __user *)(uintptr_t)req.ops_ptr,
			   req.count * sizeof(*ops))) {
		kvfree(ops);
		put_task_struct(tsk);
		return -EFAULT;
	}

	kbuf = kmalloc(KMEM_DRV_BATCH_ITEM_MAX, GFP_KERNEL);
	if (!kbuf) {
		kvfree(ops);
		put_task_struct(tsk);
		return -ENOMEM;
	}

	is_write = (req.is_write != 0);
	for (i = 0; i < req.count; ++i) {
		ssize_t res;

		if (ops[i].len == 0 || ops[i].len > KMEM_DRV_BATCH_ITEM_MAX) {
			ops[i].result = -EINVAL;
			continue;
		}
		res = kmem_rw_single(tsk, ops[i].addr,
				     (void __user *)(uintptr_t)ops[i].buf_ptr,
				     ops[i].len, is_write, kbuf, KMEM_DRV_BATCH_ITEM_MAX);
		ops[i].result = (__s32)res;
		if (res == (ssize_t)ops[i].len)
			++total_ok;
	}

	kfree(kbuf);
	put_task_struct(tsk);

	if (copy_to_user((void __user *)(uintptr_t)req.ops_ptr, ops,
			 req.count * sizeof(*ops))) {
		kvfree(ops);
		return -EFAULT;
	}
	kvfree(ops);

	req.total_ok = total_ok;
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;

	return 0;
}

static void kmem_wp_overflow(struct perf_event *bp, struct perf_sample_data *data,
			     struct pt_regs *regs)
{
	struct kmem_wp_event evt;
	unsigned long flags;
	u32 slot = (u32)(uintptr_t)bp->overflow_handler_context;
	struct arch_hw_breakpoint *info = counter_arch_bp(bp);

	if (!regs || !user_mode(regs))
		return;

	memset(&evt, 0, sizeof(evt));
	evt.tid = (u32)task_pid_nr(current);
	evt.tgid = (u32)task_tgid_nr(current);
	evt.slot = slot;
	evt.is_compat = compat_user_mode(regs) ? 1U : 0U;
	evt.hit_addr = info ? kmem_untag_addr((u64)info->trigger) : 0ULL;
	evt.watched_addr = kmem_untag_addr((u64)bp->attr.bp_addr);
	memcpy(evt.regs, regs->regs, sizeof(evt.regs));
	evt.sp = regs->sp;
	evt.pc = regs->pc;
	evt.pstate = regs->pstate;
	evt.timestamp_ns = ktime_get_ns();

	raw_spin_lock_irqsave(&g_evt_lock, flags);
	if (g_evt_count == KMEM_EVT_RING_SIZE) {
		g_evt_head = (g_evt_head + 1U) % KMEM_EVT_RING_SIZE;
		--g_evt_count;
		atomic_inc(&g_evt_dropped);
	}
	g_evt_ring[g_evt_tail] = evt;
	g_evt_tail = (g_evt_tail + 1U) % KMEM_EVT_RING_SIZE;
	++g_evt_count;
	raw_spin_unlock_irqrestore(&g_evt_lock, flags);

	irq_work_queue(&g_evt_irq_work);
}

static void kmem_wp_clear_slot_locked(u32 slot)
{
	struct kmem_wp_slot *s;
	u32 i;

	if (slot >= KMEM_DRV_MAX_WP_SLOTS)
		return;
	s = &g_slots[slot];
	if (!s->active && s->count == 0)
		return;

	for (i = 0; i < s->count; ++i) {
		if (s->entries[i].bp) {
			perf_event_disable(s->entries[i].bp);
			perf_event_release_kernel(s->entries[i].bp);
			s->entries[i].bp = NULL;
		}
		if (s->entries[i].task) {
			put_task_struct(s->entries[i].task);
			s->entries[i].task = NULL;
		}
	}
	memset(s, 0, sizeof(*s));
}

static void kmem_wp_clear_all(void)
{
	u32 i;
	unsigned long flags;

	mutex_lock(&g_wp_lock);
	for (i = 0; i < KMEM_DRV_MAX_WP_SLOTS; ++i)
		kmem_wp_clear_slot_locked(i);
	mutex_unlock(&g_wp_lock);

	raw_spin_lock_irqsave(&g_evt_lock, flags);
	g_evt_head = 0;
	g_evt_tail = 0;
	g_evt_count = 0;
	atomic_set(&g_evt_dropped, 0);
	raw_spin_unlock_irqrestore(&g_evt_lock, flags);
}

static int kmem_build_bp_attr(u64 req_addr, u32 bptype, u32 bpsize, bool is_compat,
			      struct perf_event_attr *attr, u64 *aligned_out)
{
	u64 addr = kmem_untag_addr(req_addr);
	u64 bp_len = HW_BREAKPOINT_LEN_4;
	u32 bp_type = HW_BREAKPOINT_W;

	hw_breakpoint_init(attr);
	attr->exclude_kernel = 1;
	attr->disabled = 1;
	attr->inherit = 0;

	if (bptype == KMEM_WP_EXEC) {
		bp_type = HW_BREAKPOINT_X;
		if (is_compat && (addr & 1ULL)) {
			addr &= ~1ULL;
			bp_len = HW_BREAKPOINT_LEN_2;
		} else {
			addr &= ~3ULL;
			bp_len = HW_BREAKPOINT_LEN_4;
		}
	} else {
		switch (bptype) {
		case KMEM_WP_WRITE:
			bp_type = HW_BREAKPOINT_W;
			break;
		case KMEM_WP_READ:
			bp_type = HW_BREAKPOINT_R;
			break;
		case KMEM_WP_RW:
			bp_type = HW_BREAKPOINT_RW;
			break;
		default:
			return -EINVAL;
		}

		if (bpsize <= 1U) {
			bp_len = HW_BREAKPOINT_LEN_1;
		} else if (bpsize <= 2U) {
			if ((addr & 1ULL) != 0ULL) {
				addr &= ~3ULL;
				bp_len = HW_BREAKPOINT_LEN_4;
			} else {
				bp_len = HW_BREAKPOINT_LEN_2;
			}
		} else if (bpsize <= 4U) {
			if ((addr & 3ULL) != 0ULL) {
				addr &= ~7ULL;
				bp_len = HW_BREAKPOINT_LEN_8;
			} else {
				bp_len = HW_BREAKPOINT_LEN_4;
			}
		} else {
			addr &= ~7ULL;
			bp_len = HW_BREAKPOINT_LEN_8;
		}
	}

	attr->bp_addr = addr;
	attr->bp_len = bp_len;
	attr->bp_type = bp_type;
	if (aligned_out)
		*aligned_out = addr;
	return 0;
}

static long kmem_ioctl_wp_add(unsigned long arg)
{
	struct kmem_wp_add_req req;
	struct task_struct *leader = NULL;
	struct task_struct **tasks = NULL;
	u32 task_count = 0;
	u32 i;
	int first_err = 0;
	struct kmem_wp_slot *slot;

	if (!g_has_step_fix || !g_perf_event_output_forward)
		return -ENOTSUPP;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	if (req.slot >= KMEM_DRV_MAX_WP_SLOTS)
		return -EINVAL;

	tasks = kcalloc(KMEM_DRV_MAX_WP_THREADS, sizeof(*tasks), GFP_KERNEL);
	if (!tasks)
		return -ENOMEM;

	if (req.tid > 0) {
		struct task_struct *t = kmem_get_task_by_pid((u32)req.tid);

		if (!t) {
			kfree(tasks);
			return -ESRCH;
		}
		tasks[task_count++] = t;
	} else {
		struct task_struct *t;

		leader = kmem_get_task_by_pid(req.pid);
		if (!leader) {
			kfree(tasks);
			return -ESRCH;
		}

		rcu_read_lock();
		for_each_thread(leader, t) {
			if (task_count >= KMEM_DRV_MAX_WP_THREADS)
				break;
			if (!pid_alive(t))
				continue;
			get_task_struct(t);
			tasks[task_count++] = t;
		}
		rcu_read_unlock();
		put_task_struct(leader);
		leader = NULL;
	}

	if (task_count == 0) {
		kfree(tasks);
		return -ESRCH;
	}

	mutex_lock(&g_wp_lock);
	kmem_wp_clear_slot_locked(req.slot);
	slot = &g_slots[req.slot];
	slot->pid = req.pid;
	slot->tid = req.tid;
	slot->bptype = req.bptype;
	slot->bpsize = req.bpsize;
	slot->req_addr = req.addr;

	for (i = 0; i < task_count; ++i) {
		struct perf_event_attr attr;
		struct perf_event *bp;
		u64 aligned = 0;
		bool is_compat = is_compat_thread(task_thread_info(tasks[i]));
		int err;

		err = kmem_build_bp_attr(req.addr, req.bptype, req.bpsize, is_compat,
					 &attr, &aligned);
		if (err) {
			if (!first_err)
				first_err = err;
			put_task_struct(tasks[i]);
			tasks[i] = NULL;
			continue;
		}
		if (slot->aligned_addr == 0)
			slot->aligned_addr = aligned;

		bp = perf_event_create_kernel_counter(&attr, -1, tasks[i],
						      kmem_wp_overflow,
						      (void *)(uintptr_t)req.slot);
		if (IS_ERR(bp)) {
			if (!first_err)
				first_err = (int)PTR_ERR(bp);
			put_task_struct(tasks[i]);
			tasks[i] = NULL;
			continue;
		}

		/*
		 * GKI 5.10 watchpoint_handler only triggers user single-step when
		 * uses_default_overflow_handler(bp) is true (checks orig_overflow_handler
		 * when CONFIG_BPF_SYSCALL=y). Keep custom callback + restore step_fix.
		 */
#ifdef CONFIG_BPF_SYSCALL
		WRITE_ONCE(bp->orig_overflow_handler, g_perf_event_output_forward);
#endif
		perf_event_enable(bp);

		slot->entries[slot->count].bp = bp;
		slot->entries[slot->count].task = tasks[i];
		++slot->count;
		tasks[i] = NULL;
	}

	if (slot->count == 0) {
		memset(slot, 0, sizeof(*slot));
		mutex_unlock(&g_wp_lock);
		kfree(tasks);
		return first_err ? first_err : -EINVAL;
	}

	slot->active = true;
	req.attached_threads = slot->count;
	mutex_unlock(&g_wp_lock);
	kfree(tasks);

	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;

	return 0;
}

static long kmem_ioctl_wp_del(unsigned long arg)
{
	struct kmem_wp_del_req req;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	if (req.slot >= KMEM_DRV_MAX_WP_SLOTS)
		return -EINVAL;

	mutex_lock(&g_wp_lock);
	kmem_wp_clear_slot_locked(req.slot);
	mutex_unlock(&g_wp_lock);
	return 0;
}

static u32 kmem_pop_events(struct kmem_wp_event *out, u32 max_events)
{
	unsigned long flags;
	u32 popped = 0;

	raw_spin_lock_irqsave(&g_evt_lock, flags);
	while (popped < max_events && g_evt_count > 0) {
		out[popped++] = g_evt_ring[g_evt_head];
		g_evt_head = (g_evt_head + 1U) % KMEM_EVT_RING_SIZE;
		--g_evt_count;
	}
	raw_spin_unlock_irqrestore(&g_evt_lock, flags);
	return popped;
}

static bool kmem_has_events(void)
{
	unsigned long flags;
	bool has;

	raw_spin_lock_irqsave(&g_evt_lock, flags);
	has = (g_evt_count > 0);
	raw_spin_unlock_irqrestore(&g_evt_lock, flags);
	return has;
}

static long kmem_ioctl_wp_poll(unsigned long arg)
{
	struct kmem_wp_poll_req req;
	struct kmem_wp_event *kbuf;
	u32 cap;
	u32 popped;
	long wret;

	if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
		return -EFAULT;

	if (req.max_events == 0 || !req.events_ptr) {
		req.count = 0;
		req.dropped = (u32)atomic_xchg(&g_evt_dropped, 0);
		return copy_to_user((void __user *)arg, &req, sizeof(req)) ? -EFAULT : 0;
	}

	cap = min_t(u32, req.max_events, KMEM_EVT_RING_SIZE);
	if (!kmem_has_events() && req.timeout_ms > 0) {
		unsigned long jiffies_to = msecs_to_jiffies(req.timeout_ms);

		wret = wait_event_interruptible_timeout(g_evt_wq, kmem_has_events(), jiffies_to);
		if (wret < 0)
			return wret;
	}

	kbuf = kvmalloc_array(cap, sizeof(*kbuf), GFP_KERNEL);
	if (!kbuf)
		return -ENOMEM;

	popped = kmem_pop_events(kbuf, cap);
	if (popped > 0) {
		if (copy_to_user((void __user *)(uintptr_t)req.events_ptr, kbuf,
				 popped * sizeof(*kbuf))) {
			kvfree(kbuf);
			return -EFAULT;
		}
	}
	kvfree(kbuf);

	req.count = popped;
	req.dropped = (u32)atomic_xchg(&g_evt_dropped, 0);
	if (copy_to_user((void __user *)arg, &req, sizeof(req)))
		return -EFAULT;

	return 0;
}

static long kmem_ioctl_info(unsigned long arg)
{
	struct kmem_drv_info info;
	u32 active = 0;
	u32 i;

	mutex_lock(&g_wp_lock);
	for (i = 0; i < KMEM_DRV_MAX_WP_SLOTS; ++i) {
		if (g_slots[i].active)
			++active;
	}
	mutex_unlock(&g_wp_lock);

	memset(&info, 0, sizeof(info));
	info.version = KMEM_DRV_VERSION;
	info.num_brps = g_num_brps;
	info.num_wrps = g_num_wrps;
	info.has_step_fix = g_has_step_fix ? 1U : 0U;
	info.active_slots = active;

	if (copy_to_user((void __user *)arg, &info, sizeof(info)))
		return -EFAULT;
	return 0;
}

static long kmem_drv_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	switch (cmd) {
	case KMEM_IOC_INFO:
		return kmem_ioctl_info(arg);
	case KMEM_IOC_READ:
		return kmem_ioctl_rw(arg, false);
	case KMEM_IOC_WRITE:
		return kmem_ioctl_rw(arg, true);
	case KMEM_IOC_BATCH_RW:
		return kmem_ioctl_batch_rw(arg);
	case KMEM_IOC_WP_ADD:
		return kmem_ioctl_wp_add(arg);
	case KMEM_IOC_WP_DEL:
		return kmem_ioctl_wp_del(arg);
	case KMEM_IOC_WP_CLEAR:
		kmem_wp_clear_all();
		return 0;
	case KMEM_IOC_WP_POLL:
		return kmem_ioctl_wp_poll(arg);
	default:
		return -ENOTTY;
	}
}

static int kmem_drv_release(struct inode *inode, struct file *filp)
{
	kmem_wp_clear_all();
	return 0;
}

static const struct file_operations kmem_drv_fops = {
	.owner          = THIS_MODULE,
	.unlocked_ioctl = kmem_drv_ioctl,
	.compat_ioctl   = kmem_drv_ioctl,
	.release        = kmem_drv_release,
};

static struct miscdevice kmem_drv_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name  = "kmem_drv",
	.fops  = &kmem_drv_fops,
	.mode  = 0600,
};

static int __init kmem_drv_init(void)
{
	u64 dfr0;
	int ret;

	kmem_resolve_symbols();

	dfr0 = read_sysreg(id_aa64dfr0_el1);
	g_num_brps = 1U + (u32)cpuid_feature_extract_unsigned_field(dfr0, ID_AA64DFR0_BRPS_SHIFT);
	g_num_wrps = 1U + (u32)cpuid_feature_extract_unsigned_field(dfr0, ID_AA64DFR0_WRPS_SHIFT);

	ret = misc_register(&kmem_drv_dev);
	if (ret < 0) {
		pr_err("kmem_drv: misc_register failed: %d\n", ret);
		return ret;
	}

	pr_info("kmem_drv: loaded (/dev/kmem_drv, brps=%u, wrps=%u, step_fix=%d)\n",
		g_num_brps, g_num_wrps, g_has_step_fix ? 1 : 0);
	return 0;
}

static void __exit kmem_drv_exit(void)
{
	kmem_wp_clear_all();
	irq_work_sync(&g_evt_irq_work);
	misc_deregister(&kmem_drv_dev);
	pr_info("kmem_drv: unloaded\n");
}

module_init(kmem_drv_init);
module_exit(kmem_drv_exit);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("KMem Toolkit");
MODULE_DESCRIPTION("Thin kernel-mode memory R/W and ptrace-less ARM64 HW watchpoint driver");
