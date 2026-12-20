#ifndef _KMEM_DRV_H_
#define _KMEM_DRV_H_

#ifdef __KERNEL__
#include <linux/ioctl.h>
#include <linux/types.h>
#else
#include <linux/types.h>
#include <stdint.h>
#include <sys/ioctl.h>
#endif

#define KMEM_DRV_DEVICE      "/dev/kmem_drv"
#define KMEM_DRV_VERSION     0x00010000U
#define KMEM_DRV_MAX_RW      (2U * 1024U * 1024U)
#define KMEM_DRV_MAX_BATCH   1024U
#define KMEM_DRV_BATCH_ITEM_MAX (64U * 1024U)
#define KMEM_DRV_MAX_WP_SLOTS 16U
#define KMEM_DRV_MAX_WP_THREADS 256U

#define KMEM_WP_EXEC  0U
#define KMEM_WP_WRITE 1U
#define KMEM_WP_READ  2U
#define KMEM_WP_RW    3U

struct kmem_drv_info {
	__u32 version;
	__u32 num_brps;
	__u32 num_wrps;
	__u32 has_step_fix;
	__u32 active_slots;
	__u32 reserved;
};

struct kmem_rw_req {
	__u32 pid;
	__u32 flags;
	__u64 addr;
	__u64 buf_ptr;
	__u32 len;
	__s32 bytes_done;
};

struct kmem_batch_op {
	__u64 addr;
	__u64 buf_ptr;
	__u32 len;
	__s32 result;
};

struct kmem_batch_req {
	__u32 pid;
	__u32 is_write;
	__u32 count;
	__u32 total_ok;
	__u64 ops_ptr;
};

struct kmem_wp_add_req {
	__u32 pid;
	__s32 tid;
	__u32 slot;
	__u32 bptype;
	__u32 bpsize;
	__u32 attached_threads;
	__u64 addr;
};

struct kmem_wp_del_req {
	__u32 slot;
	__u32 reserved;
};

struct kmem_wp_event {
	__u32 tid;
	__u32 tgid;
	__u32 slot;
	__u32 is_compat;
	__u64 hit_addr;
	__u64 watched_addr;
	__u64 regs[31];
	__u64 sp;
	__u64 pc;
	__u64 pstate;
	__u64 timestamp_ns;
};

struct kmem_wp_poll_req {
	__u32 timeout_ms;
	__u32 max_events;
	__u64 events_ptr;
	__u32 count;
	__u32 dropped;
};

#define KMEM_IOC_MAGIC    'K'
#define KMEM_IOC_INFO     _IOR(KMEM_IOC_MAGIC,  1, struct kmem_drv_info)
#define KMEM_IOC_READ     _IOWR(KMEM_IOC_MAGIC, 2, struct kmem_rw_req)
#define KMEM_IOC_WRITE    _IOWR(KMEM_IOC_MAGIC, 3, struct kmem_rw_req)
#define KMEM_IOC_BATCH_RW _IOWR(KMEM_IOC_MAGIC, 4, struct kmem_batch_req)
#define KMEM_IOC_WP_ADD   _IOWR(KMEM_IOC_MAGIC, 5, struct kmem_wp_add_req)
#define KMEM_IOC_WP_DEL   _IOW(KMEM_IOC_MAGIC,  6, struct kmem_wp_del_req)
#define KMEM_IOC_WP_CLEAR _IO(KMEM_IOC_MAGIC,   7)
#define KMEM_IOC_WP_POLL  _IOWR(KMEM_IOC_MAGIC, 8, struct kmem_wp_poll_req)

#endif /* _KMEM_DRV_H_ */
