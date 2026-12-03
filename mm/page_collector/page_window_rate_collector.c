// page_window_rate_collector.c
// Windowed page-access collector using kprobes + hrtimer + per-cpu buffers.
// Target: x86_64 kernels (tested conceptually for linux 6.12.x).

#include <linux/sched.h>
#include <linux/types.h>
#include <linux/sort.h>
#include <linux/min_heap.h>
#include <linux/llist.h>
#include <linux/pid.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/kprobes.h>
#include <linux/hashtable.h>
#include <linux/spinlock.h>
#include <linux/percpu.h>
#include <linux/workqueue.h>
#include <linux/ktime.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/atomic.h>
#include <linux/uaccess.h>
#include <linux/smp.h>
#include <linux/jiffies.h>

// ---------------- module parameters ----------------

MODULE_LICENSE("GPL");
MODULE_AUTHOR("TCC - Windowed Collector");
MODULE_DESCRIPTION(
	"Windowed collector for page-access co-occurrence (folio_mark_accessed + handle_mm_fault)");
MODULE_VERSION("0.4");

// ---------------- module parameters ----------------
static unsigned int on_ms = 4000; // collect window in ms
module_param(on_ms, uint, 0644);
MODULE_PARM_DESC(on_ms, "Collecting window duration in ms (default 10ms)");

static unsigned int off_ms = 1000; // idle window in ms
module_param(off_ms, uint, 0644);
MODULE_PARM_DESC(off_ms, "Idle window duration in ms (default 90ms)");

static unsigned long delta_ns = 10000000UL; // 10 ms default
module_param(delta_ns, ulong, 0644);
MODULE_PARM_DESC(delta_ns, "Delta time to consider a pair (default 10ms)");

static unsigned long instant_cooldown_ms = 1000UL; // 1000 ms default
module_param(instant_cooldown_ms, ulong, 0644);
MODULE_PARM_DESC(instant_cooldown_ms,
		 "Cooldown to load a segment instant (default 1s)");

static unsigned int sample_rate = 2; // keep every Nth event (1 = no sampling)
module_param(sample_rate, uint, 0644);
MODULE_PARM_DESC(sample_rate,
		 "Sampling rate: keep 1 every N events (default 1)");

static unsigned int buf_len = 1024; // per-cpu buffer size (events)
module_param(buf_len, uint, 0444);
MODULE_PARM_DESC(buf_len,
		 "Per-CPU buffer length (max events per window) (default 1024)");

static unsigned int hash_bits = 12; // hashtable size 2^bits
module_param(hash_bits, uint, 0444);
MODULE_PARM_DESC(hash_bits, "Bit to define hashtables size (default 12)");

static unsigned short segments_percentil = 70;
module_param(segments_percentil, ushort, 0644);
MODULE_PARM_DESC(segments_percentil,
		 "Percentil used to create segments (default p70)");

static unsigned short max_segment_size = 100;
module_param(max_segment_size, ushort, 0444);
MODULE_PARM_DESC(max_segment_size,
		 "Max of pages that a segment can have (default 100)");

static unsigned int max_report = 20000;
module_param(max_report, uint, 0444);
MODULE_PARM_DESC(max_report, "Max entries printed via /proc");

static unsigned short active = 123; // bit set to define features active
module_param(active, ushort, 0444);
MODULE_PARM_DESC(
	active,
	"Bit set to define if feature are active (segments_load, segments_count, process_count and events_file) (default 00001111)");

/* Period (ms) of the safety sweep that looks for dead processes
* (0 = disabled; the do_exit kprobe still works) */
static unsigned int exit_sweep_ms = 5000;
module_param(exit_sweep_ms, uint, 0444);
MODULE_PARM_DESC(
	exit_sweep_ms,
	"Period of the dead-process sweep in ms, 0 disables it (default 5000)");

/* garbage collector: periodic run (ms), 0 disables the periodic
* run (the memory trigger still works) */
static unsigned int gc_interval_ms = 5000;
module_param(gc_interval_ms, uint, 0644);
MODULE_PARM_DESC(gc_interval_ms,
		 "Garbage collector period in ms, 0 disables it (default 5000)");

/* allocated_bytes limit that triggers the GC (0 = auto: bytes
* allocated at init + 16 MiB) */
static unsigned long gc_limit_bytes = 0;
module_param(gc_limit_bytes, ulong, 0644);
MODULE_PARM_DESC(
	gc_limit_bytes,
	"allocated_bytes that triggers the GC, 0 = init baseline + 16MiB (default 0)");

/* minimum gap between two GC runs (protects against loops when
* nothing can be removed) */
static unsigned int gc_min_gap_ms = 1000;
module_param(gc_min_gap_ms, uint, 0644);
MODULE_PARM_DESC(gc_min_gap_ms,
		 "Minimum gap between GC runs in ms (default 1000)");

/* processes/segments not updated for this long are removed */
static unsigned int gc_stale_ms = 1000;
module_param(gc_stale_ms, uint, 0644);
MODULE_PARM_DESC(
	gc_stale_ms,
	"Entries not updated for this long (ms) are removed (default 1000)");

// ----------------- constants & helpers -----------------

// module

/* constants: module name */
#define MODULE_NAME "page_window_rate"
/* constants: module events file name */
#define MODULE_EVENTS "/tmp/page_window_rate_events.bin"

// /proc

/* constants: /proc file name */
#define PROC_NAME "page_window_rate_pairs"
/* constants: /proc file pointer */
static struct proc_dir_entry *proc_entry = NULL;

// generic

#define ID_IS_PFN_FLAG (1ULL << 63)

#define ANCHOR_FILTER_BITS 16

/* grace time between a do_exit hit and the check of the process state: the
* exiting thread has not decremented signal->live yet when the kprobe fires */
#define EXIT_GRACE_MS 100

/* max tgids purged in a single pass over the tables */
#define PURGE_BATCH 64

// extra bytes above the init baseline used when gc_limit_bytes=0
/* generic: garbage collector marging */
#define GC_AUTO_MARGIN (16UL * 1024 * 1024)

// ----------------- enums & structs -----------------

enum init_errors {
	ELOCKS = 1,
	EBUFFERS = 2,
	EMIN_HEAP = 4,
	EQUEUE_WORK = 8,
	EWORKERS = 16,
	EKPROBES = 32,
	EWINDOW = 64,
};

enum features {
	EVENTS_FILE = 1,
	EVENTS_FILLED = 2,
	EVENTS_DELAYED = 4,
	PROCESS_COUNT = 8,
	SEGMENT_COUNT = 16,
	SEGMENT_LOAD_LAZY = 32,
	SEGMENT_LOAD_INSTANT = 64,
};

enum event_type { ACCESSED = 'F', FAULT = 'H' };

enum window_state { WINDOW_OFF = 0, WINDOW_ON = 1 };

struct page_event {
	u64 ts_ns;
	pid_t pid;
	pid_t tgid;
	// either (ID_IS_PFN_FLAG | pfn) or (vaddr & PAGE_MASK)
	u64 id;
	char type;
	char comm[TASK_COMM_LEN];
};

struct recent_buf {
	// allocated at init size buf_len
	struct page_event *buf;
	// next write index [0..buf_len-1]
	unsigned int head;
	// number of valid items currently in buffer (<= buf_len)
	unsigned int count;
	spinlock_t lock;
};

// pair hashtable
struct pair_key {
	pid_t pid;
	pid_t tgid;
	u64 a;
	u64 b;
};

struct pair_entry {
	struct hlist_node node;
	struct pair_key key;
	atomic64_t count;
};

struct processor_count {
	struct hlist_node node;
	pid_t pid;
	pid_t tgid;
	atomic64_t total;
	atomic64_t dropped;
	u64 last_update_ns;
};

struct segment_pages {
	struct hlist_node node;
	bool loaded;
	pid_t pid;
	pid_t tgid;
	u64 id;
	u64 *pages;
	unsigned int head;
	unsigned int count;
	u64 last_update_ns;
	u64 last_load_ns;
};

struct load_segment {
	struct llist_node node;
	pid_t tgid;
	u64 page;
};

/* request queued by the do_exit kprobe */
struct exit_request {
	struct llist_node node;
	pid_t tgid;
};

/* summary of a finished process, shown in /proc "# exited" */
struct exited_record {
	pid_t tgid;
	unsigned int threads;
	u64 total;
	u64 dropped;
	u64 ts_ns;
	char comm[TASK_COMM_LEN];
};

/* batch of dead tgids + per tgid accumulators for the summary.
* Only used inside pw_wq (single thread), so a static instance is safe. */
struct dead_set {
	unsigned int n;
	pid_t tgid[PURGE_BATCH];
	unsigned int threads[PURGE_BATCH];
	u64 total[PURGE_BATCH];
	u64 dropped[PURGE_BATCH];
	// sweep cache (direct mapped): tgid -> is dead
	pid_t cache_tgid[PURGE_BATCH];
	bool cache_dead[PURGE_BATCH];
	bool cache_valid[PURGE_BATCH];
};

struct heap_pair_entry {
	struct pair_key key;
	u64 count;
};

typedef spinlock_t pair_lock;
typedef spinlock_t process_lock;
typedef spinlock_t segment_lock;

// ----------------- variables -----------------

static enum window_state cur_state = WINDOW_OFF;

// hashtables
static DEFINE_HASHTABLE(pair_table, 12);
static DEFINE_HASHTABLE(processors_table, 12);
static DEFINE_HASHTABLE(segments_table, 12);

// timer
static struct hrtimer window_timer;
static ktime_t kt_on;
static ktime_t kt_off;

// per-cpu recent buffers
static struct recent_buf __percpu *pcpu_bufs = NULL;

// locks
static pair_lock *pairs_locks = NULL;
static process_lock *processors_locks = NULL;
static segment_lock *segments_locks = NULL;
static unsigned int bucket_lock_count = 256; // will be tuned

/* heap: struct object */
DEFINE_MIN_HEAP(struct heap_pair_entry, heap_pair);
static struct heap_pair heap;

/* queue: struct object */
static LLIST_HEAD(load_segment_requests);

/* queue of tgids whose last thread entered do_exit */
static LLIST_HEAD(exit_requests);

/* working set of the purge (pw_wq only) */
static struct dead_set purge_set;

// stats
static atomic64_t stat_events = ATOMIC64_INIT(0);
static atomic64_t stat_dropped = ATOMIC64_INIT(0);
static atomic64_t stat_pairs = ATOMIC64_INIT(0);

static atomic64_t folio_mark_hits = ATOMIC_INIT(0);
static atomic64_t handle_fault_hits = ATOMIC_INIT(0);

static atomic64_t stat_segments = ATOMIC64_INIT(0);
static atomic64_t stat_segments_loaded = ATOMIC64_INIT(0);

static atomic_long_t allocated_bytes = ATOMIC_LONG_INIT(0);
static atomic_long_t allocated_count = ATOMIC_LONG_INIT(0);

// live entries per table (stat_pairs/stat_segments are cumulative)
static atomic64_t stat_pairs_live = ATOMIC64_INIT(0);
static atomic64_t stat_processors_live = ATOMIC64_INIT(0);
static atomic64_t stat_segments_live = ATOMIC64_INIT(0);

// process exit handling stats
static atomic64_t stat_exit_events = ATOMIC64_INIT(0);
static atomic64_t stat_purged_procs = ATOMIC64_INIT(0);
static atomic64_t stat_purged_pairs = ATOMIC64_INIT(0);
static atomic64_t stat_purged_segments = ATOMIC64_INIT(0);
static atomic64_t stat_purged_processors = ATOMIC64_INIT(0);
static atomic64_t stat_purged_events = ATOMIC64_INIT(0);

// garbage collector state and stats
static bool gc_ready = false; // true only while pw_wq accepts GC work
static unsigned long gc_limit_eff = ULONG_MAX; // effective limit in bytes
static atomic64_t gc_last_ns = ATOMIC64_INIT(0); // coarse clock
static atomic_t gc_pressure = ATOMIC_INIT(0); // set by the memory trigger
static atomic64_t stat_gc_runs = ATOMIC64_INIT(0);
static atomic64_t stat_gc_pairs_removed = ATOMIC64_INIT(0);
static atomic64_t stat_gc_processors_removed = ATOMIC64_INIT(0);
static atomic64_t stat_gc_segments_removed = ATOMIC64_INIT(0);
static atomic64_t stat_gc_last_us = ATOMIC64_INIT(0);

// workqueue for processing window
static struct workqueue_struct *pw_wq;
static struct delayed_work process_work_exit;
static struct delayed_work process_work_sweep;
static struct delayed_work process_work_gc;
static struct delayed_work process_work_events_delayed;
static struct work_struct process_work_events_filled;
static struct work_struct process_work_segments;
static struct work_struct process_work_load_segment;
static unsigned int process_interval_ms = 500;

// events file
static struct file *events_file;
static loff_t events_file_pos;

// generic
static unsigned long *anchor_filter = NULL;

// ----------------- utils -----------------

// garbage collector

/*
* utils: ask the GC to run now.
* Safe in atomic context (kprobe, locks held): only touches atomics and
* mod_delayed_work. Throttled by gc_min_gap_ms so that it cannot loop when
* the GC has nothing to remove.
*/
static void gc_request(void)
{
	u64 now, last;

	if (!READ_ONCE(gc_ready) || !pw_wq)
		return;

	now = ktime_get_coarse_ns();
	last = atomic64_read(&gc_last_ns);

	if (now > last &&
	    now - last < (u64)READ_ONCE(gc_min_gap_ms) * NSEC_PER_MSEC)
		return;

	// only one caller wins the right to request
	if (atomic64_cmpxchg(&gc_last_ns, last, now) != last)
		return;

	atomic_set(&gc_pressure, 1);
	mod_delayed_work(pw_wq, &process_work_gc, 0);
}

// allocation & deallocation

/* Header to manage allocations */
struct allocation_header {
	size_t size;
};

/* utils: tracke allocations with head */
static void *tracked_alloc(size_t size, gfp_t flags)
{
	struct allocation_header *header;

	header = kmalloc(sizeof(*header) + size, flags);
	if (!header)
		return NULL;

	header->size = size;

	atomic_long_add(size, &allocated_bytes);
	atomic_long_inc(&allocated_count);

	// memory trigger of the garbage collector
	if (atomic64_read(&allocated_bytes) >= READ_ONCE(gc_limit_eff))
		gc_request();

	return header + 1;
}

/* utils: alloc with GFP_ATOMIC */
static void *allocation(size_t size)
{
	return tracked_alloc(size, GFP_ATOMIC);
}

/* utils: alloc a array with GFP_KERNEL */
static void *aallocation(u64 count, size_t size)
{
	return tracked_alloc(count * size, GFP_KERNEL);
}

/* utils: dealloc a poiter usding header */
static void deallocation(void *ptr)
{
	struct allocation_header *header;

	if (!ptr)
		return;

	header = (struct allocation_header *)ptr - 1;

	atomic_long_sub(header->size, &allocated_bytes);
	atomic_long_dec(&allocated_count);

	kfree(header);
}

// features

/* utils: is active */
static bool is_active(enum features feat)
{
	return active & feat;
}

/* utils: is not active */
static bool is_not_active(enum features feat)
{
	return !is_active(feat);
}

// hashtables

/* utils: calculate hashtable key hash with two values */
static inline u32 pair_hash_u64(u64 a, u64 b)
{
	u64 h = a;

	h ^= b + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);

	h ^= h >> 33;
	h *= 0xff51afd7ed558ccdULL;
	h ^= h >> 33;
	h *= 0xc4ceb9fe1a85ec53ULL;
	h ^= h >> 33;

	return (u32)h;
}

/* utils: calculate hashtable key hash with three values */
static inline u32 triple_hash_u64(u64 a, u64 b, u64 c)
{
	return pair_hash_u64(b ^ (a * 0x9e3779b97f4a7c15ULL), c);
}

/* utils: map hashbucket -> lock index */
static inline unsigned int lock_index_for_bucket(u32 bucket)
{
	// bucket_lock_count must be power of two
	return bucket & (bucket_lock_count - 1);
}

// segments

/* utils: calculate percentil */
static u64 calculate_percentil(int percentil, u64 elements)
{
	u64 per = (elements * percentil) / 100;
	return clamp(per, 0, elements - 1);
}

// ----------------- global access -----------------

// segments

/* global: find task and load a segment if feature is active
 * only if feature 'SEGMENT_LOAD_LAZY' or 'SEGMENT_LOAD_INSTANT' is active
 * */
static void prefetch_segment(struct segment_pages *segment, segment_lock *lock,
			     bool instant);

/*
 * global: get segemnt by current->tgid and fault page and load
 * only if feature 'SEGMENT_LOAD_INSTANT' is active
 */
static void prefetch_segment_by_id(pid_t tgid, u64 id);

/*
 * global: walk through segments_table and load segments
 * only if feature 'SEGMENT_LOAD_LAZY' is active
 */
static void prefetch_segments(void);

/* global: define if segment is loaded or not
 * only if some 'SEGMENT_LOAD_*' is active
 * */
static void mark_segment_as(struct segment_pages *segment, bool loaded)
{
	if (is_not_active(SEGMENT_LOAD_LAZY | SEGMENT_LOAD_INSTANT))
		return;

	if (loaded)
		segment->last_load_ns = ktime_get_ns();

	if (segment->loaded == loaded)
		return;

	segment->loaded = loaded;
	if (loaded)
		atomic64_inc(&stat_segments_loaded);
	else
		atomic64_dec(&stat_segments_loaded);
}

/* global: find a segment and define if it is loaded or not
 * only if some 'SEGMENT_LOAD_*' is active
 * */
static void mark_segment_by_id_as(pid_t tgid, u64 id, bool loaded)
{
	if (is_not_active(SEGMENT_LOAD_LAZY | SEGMENT_LOAD_INSTANT))
		return;

	struct segment_pages *entry;
	u32 h32 = pair_hash_u64(tgid, id);
	u32 bucket = hash_min(h32, HASH_BITS(segments_table));
	unsigned int li = lock_index_for_bucket(bucket);

	spin_lock(&segments_locks[li]);
	hash_for_each_possible(segments_table, entry, node, h32) {
		if (entry->tgid == tgid && entry->id == id) {
			mark_segment_as(entry, loaded);
			spin_unlock(&segments_locks[li]);
			return;
		}
	}
	spin_unlock(&segments_locks[li]);
}

/* global: push a request of struct load_segment
 * only if has a workqueue and 'SEGMENT_LOAD_INSTANT' is active
 * */
static void push_load_request(pid_t tgid, u64 page)
{
	if (is_not_active(SEGMENT_LOAD_INSTANT) || !pw_wq)
		return;

	struct load_segment *req;

	req = allocation(sizeof(*req));
	if (!req)
		return;

	req->tgid = tgid;
	req->page = page;

	llist_add(&req->node, &load_segment_requests);
	queue_work(pw_wq, &process_work_load_segment);
}

/* global: find a segment and define if it is loaded or not
 * only if some SEGMENT_LOAD_* is active
 * */
static void free_load_requests(void)
{
	struct llist_node *node;

	node = llist_del_all(&load_segment_requests);

	while (node) {
		struct load_segment *req;
		struct llist_node *next = node->next;

		req = llist_entry(node, struct load_segment, node);

		deallocation(req);
		node = next;
	}
}

// anchor filter

/* anchor filter: bit index of (tgid, page) */
static inline unsigned int anchor_filter_index(pid_t tgid, u64 id)
{
	return pair_hash_u64(tgid, id) >> (32 - ANCHOR_FILTER_BITS);
}

/* anchor filter: mark (tgid, page) as ancher of a segment */
static void anchor_filter_set(pid_t tgid, u64 id)
{
	if (anchor_filter)
		set_bit(anchor_filter_index(tgid, id), anchor_filter);
}

/* anchor filter: hot path test (no lock, no allocation) */
static inline bool anchor_filter_test(pid_t tgid, u64 id)
{
	unsigned long *filter = READ_ONCE(anchor_filter);

	if (!filter)
		return true;

	return test_bit(anchor_filter_index(tgid, id), filter);
}

/* anchor filter: allocate (non fatal) */
static void alloc_anchor_filter(void)
{
	anchor_filter = aallocation(BITS_TO_LONGS(1UL << ANCHOR_FILTER_BITS),
				    sizeof(unsigned long));
	if (!anchor_filter) {
		pr_warn("%s: could not allocate anchor filter, loading every event\n",
			MODULE_NAME);
		return;
	}

	bitmap_zero(anchor_filter, 1UL << ANCHOR_FILTER_BITS);
}

/* anchor filter: free */
static void free_anchor_filter(void)
{
	unsigned long *filter = anchor_filter;

	WRITE_ONCE(anchor_filter, NULL);
	deallocation(filter);
}

// ----------------- heap tree -----------------

/* heap: comparator to ordenate heap */
static int heap_pair_entry_cmp(const void *lhs, const void *rhs)
{
	const struct heap_pair_entry *a = lhs;
	const struct heap_pair_entry *b = rhs;

	if (a->count < b->count)
		return -1;

	if (a->count > b->count)
		return 1;

	return 0;
}

/* heap: order min heap by less */
static bool heap_pair_less(const void *lhs, const void *rhs, void *args)
{
	const struct heap_pair_entry *a = lhs;
	const struct heap_pair_entry *b = rhs;

	return a->count < b->count;
}

/* heap: min heap callbacks */
static const struct min_heap_callbacks heap_callbacks = {
	.less = heap_pair_less,
	.swp = NULL,
};

/* heap: insert a element in heap */
static void heap_push(struct heap_pair_entry entry)
{
	struct heap_pair_entry *min;

	if (heap.nr < heap.size) {
		min_heap_push_inline(&heap, &entry, &heap_callbacks, NULL);

		return;
	}

	min = min_heap_peek_inline(&heap);

	if (min && entry.count > min->count) {
		min_heap_pop_push_inline(&heap, &entry, &heap_callbacks, NULL);
	}
}

/* heap: walk through pair table and insert heap  */
static void fill_heap_pair_entry(void)
{
	struct pair_entry *entry;
	unsigned int bkt;

	heap.nr = 0;

	hash_for_each(pair_table, bkt, entry, node) {
		struct heap_pair_entry item = {
			.key = entry->key,
			.count = atomic64_read(&entry->count),
		};
		heap_push(item);
	}
}

// ----------------- buffers -----------------

/* buffer: alloc buffers */
static int alloc_percpu_buffers(unsigned int len)
{
	int cpu;
	pcpu_bufs = alloc_percpu(struct recent_buf);
	if (!pcpu_bufs)
		return -ENOMEM;

	for_each_possible_cpu(cpu) {
		struct recent_buf *rb = per_cpu_ptr(pcpu_bufs, cpu);
		rb->buf = aallocation(len, sizeof(struct page_event));
		if (!rb->buf)
			return -ENOMEM;

		rb->head = 0;
		rb->count = 0;
		spin_lock_init(&rb->lock);
	}

	return 0;
}

/* buffer: free buffers */
static void free_percpu_buffers(void)
{
	int cpu;
	if (!pcpu_bufs)
		return;

	for_each_possible_cpu(cpu) {
		struct recent_buf *rb = per_cpu_ptr(pcpu_bufs, cpu);
		if (rb && rb->buf) {
			deallocation(rb->buf);
			rb->buf = NULL;
		}
	}

	free_percpu(pcpu_bufs);
	pcpu_bufs = NULL;
}

// ---------------- bucket locks ----------------

/* lock: init locks */
static void init_bucket_locks(unsigned int buckets)
{
	unsigned int p = 1;
	while (p < 256 && p < buckets)
		p <<= 1;

	bucket_lock_count = p;
	pairs_locks = aallocation(bucket_lock_count, sizeof(spinlock_t));
	processors_locks = aallocation(bucket_lock_count, sizeof(spinlock_t));
	segments_locks = aallocation(bucket_lock_count, sizeof(spinlock_t));

	if (!pairs_locks || !processors_locks || !segments_locks) {
		bucket_lock_count = 1;
		pr_warn("%s: could not allocate bucket locks, using 1\n",
			MODULE_NAME);
		return;
	}

	for (unsigned int i = 0; i < bucket_lock_count; ++i) {
		spin_lock_init(&pairs_locks[i]);
		spin_lock_init(&processors_locks[i]);
		spin_lock_init(&segments_locks[i]);
	}
}

/* lock: free locks */
static void free_bucket_locks(void)
{
	if (pairs_locks) {
		deallocation(pairs_locks);
		pairs_locks = NULL;
	}

	if (processors_locks) {
		deallocation(processors_locks);
		processors_locks = NULL;
	}

	if (segments_locks) {
		deallocation(segments_locks);
		segments_locks = NULL;
	}
}

// ---------------- hashtables ----------------

// pair table

/* pair_table: incrementation */
static void pair_table_inc(pid_t pid, pid_t tgid, u64 a, u64 b)
{
	struct pair_entry *entry;
	u32 h32 = triple_hash_u64(tgid, a, b);
	u32 bucket = hash_min(h32, HASH_BITS(pair_table));
	unsigned int li = lock_index_for_bucket(bucket);

	if (!pairs_locks)
		return;

	spin_lock(&pairs_locks[li]);
	hash_for_each_possible(pair_table, entry, node, h32) {
		if (entry->key.tgid == tgid && entry->key.a == a &&
		    entry->key.b == b) {
			atomic64_inc(&entry->count);
			spin_unlock(&pairs_locks[li]);
			atomic64_inc(&stat_pairs);
			return;
		}
	}

	// not found -> create
	entry = (struct pair_entry *)allocation(sizeof(*entry));
	if (!entry) {
		spin_unlock(&pairs_locks[li]);
		return;
	}

	entry->key.pid = pid;
	entry->key.tgid = tgid;
	entry->key.a = a;
	entry->key.b = b;
	atomic64_set(&entry->count, 1);
	hash_add(pair_table, &entry->node, h32);

	mark_segment_by_id_as(tgid, a, false);

	spin_unlock(&pairs_locks[li]);
	atomic64_inc(&stat_pairs);
	atomic64_inc(&stat_pairs_live);
}

/* pair_table: free */
static void free_pair_table(void)
{
	struct pair_entry *entry;
	struct hlist_node *tmp;
	unsigned bkt;

	hash_for_each_safe(pair_table, bkt, tmp, entry, node) {
		hash_del(&entry->node);
		deallocation(entry);
	}
}

// processor table

/* processor_table: incrementation
 * only if feature 'PROCESS_COUNT' is active
 * */
static void processors_table_inc(pid_t pid, pid_t tgid, u64 page, bool dropped)
{
	if (is_not_active(PROCESS_COUNT))
		return;

	struct processor_count *entry;
	u32 h32 = pair_hash_u64(pid, tgid);
	u32 bucket = hash_min(h32, HASH_BITS(processors_table));
	unsigned int li = lock_index_for_bucket(bucket);

	if (!processors_locks)
		return;

	spin_lock(&processors_locks[li]);
	hash_for_each_possible(processors_table, entry, node, h32) {
		if (entry->pid == pid && entry->tgid == tgid) {
			if (dropped)
				atomic64_inc(&entry->dropped);
			atomic64_inc(&entry->total);
			spin_unlock(&processors_locks[li]);
			return;
		}
	}

	// not found -> create
	entry = (struct processor_count *)allocation(sizeof(*entry));
	if (!entry) {
		spin_unlock(&processors_locks[li]);
		return;
	}

	entry->pid = pid;
	entry->tgid = tgid;
	atomic64_set(&entry->total, 1);
	atomic64_set(&entry->dropped, dropped);
	atomic64_inc(&stat_processors_live);

	hash_add(processors_table, &entry->node, h32);

	spin_unlock(&processors_locks[li]);
}

/* processor_table: incrementation */
static void free_processors_table(void)
{
	struct processor_count *entry;
	struct hlist_node *tmp;
	unsigned bkt;
	hash_for_each_safe(processors_table, bkt, tmp, entry, node) {
		hash_del(&entry->node);
		deallocation(entry);
	}
}

// segments table

/* segments_table: incrementation
 * only if feature 'SEGMENT_COUNT' is active
 * */
static void segments_table_inc(pid_t pid, pid_t tgid, u64 id, u64 page)
{
	if (is_not_active(SEGMENT_COUNT))
		return;

	struct segment_pages *entry;
	u32 h32 = pair_hash_u64(tgid, id);
	u32 bucket = hash_min(h32, HASH_BITS(segments_table));
	unsigned int li = lock_index_for_bucket(bucket);

	if (!segments_locks)
		return;

	spin_lock(&segments_locks[li]);
	hash_for_each_possible(segments_table, entry, node, h32) {
		if (entry->tgid == tgid && entry->id == id) {
			unsigned int k;
			bool know = false;

			for (k = 0; k < entry->count; k++) {
				know = entry->pages[k] == page;
				if (know)
					break;
			}

			if (!know) {
				entry->pages[entry->head] = page;
				entry->head =
					(entry->head + 1) % max_segment_size;
				if (entry->count < max_segment_size)
					entry->count++;
			}
			entry->last_update_ns = ktime_get_ns();

			spin_unlock(&segments_locks[li]);
			return;
		}
	}

	// not found -> create
	entry = (struct segment_pages *)allocation(sizeof(*entry));
	if (!entry) {
		spin_unlock(&segments_locks[li]);
		return;
	}

	entry->pages = (u64 *)allocation(max_segment_size * sizeof(u64));
	if (!entry->pages) {
		deallocation(entry);
		spin_unlock(&segments_locks[li]);
		return;
	}

	entry->pid = pid;
	entry->tgid = tgid;
	entry->id = id;
	entry->pages[0] = page;
	entry->head = 1;
	entry->count = 1;
	entry->loaded = false;
	entry->last_update_ns = ktime_get_ns();
	entry->last_load_ns = 0;
	atomic64_inc(&stat_segments);
	atomic64_inc(&stat_segments_live);

	hash_add(segments_table, &entry->node, h32);
	anchor_filter_set(tgid, id);

	spin_unlock(&segments_locks[li]);
}

/* segments_table: free */
static void free_segments_table(void)
{
	struct segment_pages *entry;
	struct hlist_node *tmp;
	unsigned bkt;
	hash_for_each_safe(segments_table, bkt, tmp, entry, node) {
		hash_del(&entry->node);
		deallocation(entry->pages);
		deallocation(entry);
	}
}

// ---------------- events ----------------

/* events: push events in temporary buffer */
static void push_event_to_percpu(u64 id, enum event_type type)
{
	struct recent_buf *rb = this_cpu_ptr(pcpu_bufs);
	unsigned long flags;

	const pid_t pid = current->pid;
	const pid_t tgid = current->tgid;

	if (is_active(EVENTS_FILLED)) {
		if (rb->head == 0 && rb->count != 0 && pw_wq) {
			queue_work(pw_wq, &process_work_events_filled);
		}
	}

	if (is_active(SEGMENT_LOAD_INSTANT) && anchor_filter_test(tgid, id)) {
		push_load_request(tgid, id);
	}

	// simple sampling based on total events (not perfect but ok)
	if ((atomic64_read(&stat_events) % max(sample_rate, 2u)) != 0) {
		atomic64_inc(&stat_dropped);
		atomic64_inc(&stat_events);

		processors_table_inc(pid, tgid, id, 1);
		return;
	}

	// Very small fast critical section
	spin_lock_irqsave(&rb->lock, flags);

	rb->buf[rb->head].ts_ns = ktime_get_ns();
	rb->buf[rb->head].pid = pid;
	rb->buf[rb->head].tgid = tgid;
	memcpy(rb->buf[rb->head].comm, current->comm, TASK_COMM_LEN);

	rb->buf[rb->head].id = id;
	rb->buf[rb->head].type = type;
	rb->head = (rb->head + 1) % buf_len;

	if (rb->count < buf_len)
		rb->count++;

	processors_table_inc(pid, tgid, id, 0);

	spin_unlock_irqrestore(&rb->lock, flags);

	atomic64_inc(&stat_events);
}

/* events:
 *	Copy up to max_items from per-cpu buffer into out_buf.
 *	Returns number of items copied.
 */
static unsigned int snapshot_percpu_buffer(int cpu, struct page_event *out_buf,
					   unsigned int max_items)
{
	struct recent_buf *rb = per_cpu_ptr(pcpu_bufs, cpu);
	unsigned long flags;
	unsigned int cmax, cnt = 0, idx, i;

	spin_lock_irqsave(&rb->lock, flags);
	cmax = rb->count;
	if (cmax > max_items)
		cmax = max_items;

	// oldest idx:
	idx = (rb->head - rb->count + buf_len) % buf_len;
	for (i = 0; i < cmax; ++i) {
		struct page_event p = rb->buf[idx];

		// invalidate event
		rb->buf[idx].pid = 0;
		rb->buf[idx].id = 0;
		rb->count--;
		idx = (idx + 1) % buf_len;

		if (!p.pid || !p.id)
			continue;

		out_buf[cnt++] = p;
	}

	spin_unlock_irqrestore(&rb->lock, flags);
	return cnt;
}

// ---------------- file helper ----------------

/* file: open event file stream
 * only if feature 'EVENTS_FILE' is active
 * */
static int open_events_file(void)
{
	if (is_not_active(EVENTS_FILE))
		return -1;

	events_file =
		filp_open(MODULE_EVENTS, O_WRONLY | O_CREAT | O_TRUNC, 0644);

	if (IS_ERR(events_file)) {
		int ret = PTR_ERR(events_file);
		events_file = NULL;
		return ret;
	}

	events_file_pos = 0;
	return 0;
}

/* file: write events in file if file was opened */
static void write_events(struct page_event *snap, int cnt)
{
	if (!events_file || cnt == 0)
		return;

	kernel_write(events_file, snap, cnt * sizeof(struct page_event),
		     &events_file_pos);
}

/* file: close events file stream */
static void close_events_file(void)
{
	if (events_file) {
		filp_close(events_file, NULL);
		events_file = NULL;
	}
}

// ---------------- processors ----------------

// events

/* processors: consume snapshots and compute pairs */
static void process_events(struct work_struct *work)
{
	int cpu;
	unsigned int max_items = buf_len;
	struct page_event *snap = NULL;

	// allocate snapshot buffer once (per CPU we reuse)
	snap = (struct page_event *)aallocation(max_items,
						sizeof(struct page_event));
	if (!snap) {
		pr_warn("%s: cannot allocate snapshot buffer\n", MODULE_NAME);
		return;
	}

	// For each CPU, copy its buffer and then for each pair (i<j) within the snapshot,
	// if timestamps within window (they should already be), increment pair.
	unsigned int i, j;
	for_each_possible_cpu(cpu) {
		unsigned int cnt = snapshot_percpu_buffer(cpu, snap, max_items);
		if (cnt == 0)
			continue;

		// nested loops: for each i, j>i, increment pair if within on_ms (they are from same window)
		// We assume these events are all from the same window, so we pair all i<j
		u64 ts_i;
		u64 id_i;
		u64 ts_j;
		u64 id_j;
		for (i = 0; i < cnt; ++i) {
			if (snap[i].type != FAULT)
				continue;

			ts_i = snap[i].ts_ns;
			id_i = snap[i].id;
			for (j = i + 1; j < cnt; ++j) {
				ts_j = snap[j].ts_ns;
				if (snap[j].type != FAULT ||
				    snap[i].tgid != snap[j].tgid || ts_j < ts_i)
					continue;
				if (ts_j - ts_i > delta_ns)
					break;
				id_j = snap[j].id;

				// increment pair id_i -> id_j
				pair_table_inc(snap[i].pid, snap[i].tgid, id_i,
					       id_j);
			}
		}

		write_events(snap, cnt);
	}

	deallocation(snap);

	pr_debug("%s: processed window (pairs total ~ %lld)\n", MODULE_NAME,
		 (long long)atomic64_read(&stat_pairs));
}

/* processors: schedule process_work_events */
static void schedule_processing(unsigned long delay_ms)
{
	if (!pw_wq)
		return;
	queue_delayed_work(pw_wq, &process_work_events_delayed, delay_ms);
}

/* processors: wrapper for process events and schedule next */
static void process_events_fn(struct work_struct *work)
{
	process_events(work);
	// reschedule periodic processing (keeps sampling up-to-date)
	schedule_processing(process_interval_ms);
}

// segments

/* global-implementation: find task and load a segment if feature is active
 * only if feature 'SEGMENT_LOAD_LAZY' or 'SEGMENT_LOAD_INSTANT' is active
 * */
static void prefetch_segment(struct segment_pages *segment, segment_lock *lock,
			     bool instant)
{
	if (is_not_active(SEGMENT_LOAD_LAZY | SEGMENT_LOAD_INSTANT))
		return;

	unsigned int idx, i, out;
	unsigned int count;
	unsigned int head;

	struct pid *pid;
	struct task_struct *task;
	u8 value;

	spin_lock(lock);
	if (instant && instant_cooldown_ms) {
		u64 now = ktime_get_ns();
		u64 last = segment->last_load_ns;

		if (last &&
		    (now < last ||
		     now - last < instant_cooldown_ms * NSEC_PER_MSEC)) {
			spin_unlock(lock);
			return;
		}
	} else if (segment->loaded) {
		spin_unlock(lock);
		return;
	}

	count = segment->count;
	head = segment->head;

	spin_unlock(lock);

	pid = find_get_pid(segment->pid);
	if (!pid)
		return;

	task = get_pid_task(pid, PIDTYPE_PID);
	put_pid(pid);

	if (!task)
		return;

	for (i = 0; i < count; i++) {
		idx = (head - count + max_segment_size + i) % max_segment_size;
		unsigned long long addr = segment->pages[idx];

		if ((addr & ID_IS_PFN_FLAG))
			continue;

		out = access_process_vm(task, addr, &value, sizeof(value), 0);
		if (out == 0) {
			pr_debug(
				"%s: prefetch failed pid=%d tgid=%d addr=%llx\n",
				MODULE_NAME, segment->pid, segment->tgid, addr);
		}
	}

	put_task_struct(task);

	spin_lock(lock);
	mark_segment_as(segment, true);
	spin_unlock(lock);
}

/*
 * global: get segemnt by current->tgid and fault page and load
 * only if feature 'SEGMENT_LOAD_INSTANT' is active
 */
static void prefetch_segment_by_id(pid_t tgid, u64 id)
{
	if (is_not_active(SEGMENT_LOAD_INSTANT))
		return;

	struct segment_pages *entry;
	u32 h32 = pair_hash_u64(tgid, id);
	u32 bucket = hash_min(h32, HASH_BITS(segments_table));
	unsigned int li = lock_index_for_bucket(bucket);

	hash_for_each_possible(segments_table, entry, node, h32) {
		if (entry->tgid == tgid && entry->id == id) {
			prefetch_segment(entry, &segments_locks[li], true);
			break;
		}
	}
}

/*
 * global-implementation: walk through segments_table and load segments
 * only if feature 'SEGMENT_LOAD_LAZY' is active
 */
static void prefetch_segments(void)
{
	if (is_not_active(SEGMENT_LOAD_LAZY))
		return;

	struct segment_pages *entry;
	unsigned int bucket;

	hash_for_each(segments_table, bucket, entry, node) {
		unsigned int li = lock_index_for_bucket(bucket);
		prefetch_segment(entry, &segments_locks[li], false);
	}
}

/*
 * processors: consume heap with pair_table elements and create segments
 * only if feature 'SEGMENT_COUNT' is active
 */
static void process_segments(struct work_struct *work)
{
	if (is_not_active(SEGMENT_COUNT))
		return;

	struct heap_pair_entry *entry;
	int per, size;
	u64 limit;

	fill_heap_pair_entry();
	if (heap.nr <= 0)
		return;

	sort(heap.data, heap.nr, sizeof(*heap.data), heap_pair_entry_cmp, NULL);

	size = heap.nr;
	per = calculate_percentil(segments_percentil, size);

	limit = heap.data[size - 1].count;
	limit = calculate_percentil(segments_percentil, limit);

	for (int i = size - 1; i >= per; i--) {
		entry = &heap.data[i];
		if (entry->count < limit)
			break;

		segments_table_inc(entry->key.pid, entry->key.tgid,
				   entry->key.a, entry->key.b);
	}

	prefetch_segments();
}

/*
 * processors: get the load values to segment load
 * only if feature 'SEGMENT_LOAD_INSTANT' is active
 */
static void process_load_segment(struct work_struct *work)
{
	if (is_not_active(SEGMENT_LOAD_INSTANT))
		return;

	struct llist_node *node;

	while ((node = llist_del_all(&load_segment_requests)) != NULL) {
		node = llist_reverse_order(node);

		while (node) {
			struct load_segment *req;
			struct llist_node *next = node->next;

			req = llist_entry(node, struct load_segment, node);
			prefetch_segment_by_id(req->tgid, req->page);

			deallocation(req);
			node = next;
		}
	}
}

// ---------------- finished processes ----------------

/* exit: free requests that were not consumed */
static void free_exit_requests(void)
{
	struct llist_node *node = llist_del_all(&exit_requests);

	while (node) {
		struct exit_request *req;
		struct llist_node *next = node->next;

		req = llist_entry(node, struct exit_request, node);
		deallocation(req);
		node = next;
	}
}

/* exit: index of tgid in the set, or -1 */
static int dead_set_index(const struct dead_set *set, pid_t tgid)
{
	unsigned int i;

	for (i = 0; i < set->n; i++)
		if (set->tgid[i] == tgid)
			return i;

	return -1;
}

/*
* exit: true when every thread of the group already left do_exit
* (signal->live == 0) or when the pid does not exist anymore.
* A zombie leader with live threads is NOT dead. No refs are taken.
*/
static bool tgid_is_dead(pid_t tgid)
{
	struct pid *pid;
	struct task_struct *task;
	struct signal_struct *sig;
	bool dead;

	rcu_read_lock();
	pid = find_pid_ns(tgid, &init_pid_ns);
	task = pid ? pid_task(pid, PIDTYPE_TGID) : NULL;
	sig = task ? READ_ONCE(task->signal) : NULL;
	dead = !sig || atomic_read(&sig->live) == 0;
	rcu_read_unlock();

	return dead;
}

/* exit: drop events of dead processes from the per-cpu buffers.
* Slots are only invalidated (pid=0, id=0): head and count are NOT touched.
* snapshot_percpu_buffer skips invalid slots and, since they are still inside
* its [head - count, head) window, takes them out of 'count' when it drains. */
static void purge_percpu_buffers(struct dead_set *set)
{
	const unsigned int chunk = 256;
	unsigned long flags;
	unsigned int i, from;
	int cpu;

	if (!pcpu_bufs)
		return;

	for_each_possible_cpu(cpu) {
		struct recent_buf *rb = per_cpu_ptr(pcpu_bufs, cpu);

		if (!rb->buf)
			continue;

		// short critical sections: the kprobe of this cpu spins on rb->lock
		for (from = 0; from < buf_len; from += chunk) {
			unsigned int to = min(from + chunk, buf_len);

			spin_lock_irqsave(&rb->lock, flags);
			for (i = from; i < to; i++) {
				struct page_event *ev = &rb->buf[i];

				if (ev->pid &&
				    dead_set_index(set, ev->tgid) >= 0) {
					ev->pid = 0;
					ev->id = 0;
					atomic64_inc(&stat_purged_events);
				}
			}
			spin_unlock_irqrestore(&rb->lock, flags);
		}

		cond_resched();
	}
}

/* exit: remove pairs of dead processes */
static void purge_pair_table(struct dead_set *set)
{
	struct pair_entry *entry;
	struct hlist_node *tmp;
	unsigned int bkt;

	if (!pairs_locks)
		return;

	for (bkt = 0; bkt < HASH_SIZE(pair_table); bkt++) {
		unsigned int li = lock_index_for_bucket(bkt);

		spin_lock(&pairs_locks[li]);
		hlist_for_each_entry_safe(entry, tmp, &pair_table[bkt], node) {
			if (dead_set_index(set, entry->key.tgid) < 0)
				continue;

			hash_del(&entry->node);
			deallocation(entry);
			atomic64_dec(&stat_pairs_live);
			atomic64_inc(&stat_purged_pairs);
		}
		spin_unlock(&pairs_locks[li]);

		if (!(bkt & 63))
			cond_resched();
	}
}

/* exit: remove segments of dead processes */
static void purge_segments_table(struct dead_set *set)
{
	struct segment_pages *entry;
	struct hlist_node *tmp;
	unsigned int bkt;

	if (!segments_locks)
		return;

	for (bkt = 0; bkt < HASH_SIZE(segments_table); bkt++) {
		unsigned int li = lock_index_for_bucket(bkt);

		spin_lock(&segments_locks[li]);
		hlist_for_each_entry_safe(entry, tmp, &segments_table[bkt],
					  node) {
			if (dead_set_index(set, entry->tgid) < 0)
				continue;

			// keeps stat_segments_loaded coherent
			mark_segment_as(entry, false);

			hash_del(&entry->node);
			deallocation(entry->pages);
			deallocation(entry);
			atomic64_dec(&stat_segments_live);
			atomic64_inc(&stat_purged_segments);
		}
		spin_unlock(&segments_locks[li]);

		if (!(bkt & 63))
			cond_resched();
	}
}

/* exit: remove threads of dead processes, accumulating the summary */
static void purge_processors_table(struct dead_set *set)
{
	struct processor_count *entry;
	struct hlist_node *tmp;
	unsigned long flags;
	unsigned int bkt;

	if (!processors_locks)
		return;

	for (bkt = 0; bkt < HASH_SIZE(processors_table); bkt++) {
		unsigned int li = lock_index_for_bucket(bkt);

		spin_lock_irqsave(&processors_locks[li], flags);
		hlist_for_each_entry_safe(entry, tmp, &processors_table[bkt],
					  node) {
			int idx = dead_set_index(set, entry->tgid);

			if (idx < 0)
				continue;

			set->threads[idx]++;
			set->total[idx] += atomic64_read(&entry->total);
			set->dropped[idx] += atomic64_read(&entry->dropped);

			hash_del(&entry->node);
			deallocation(entry);
			atomic64_dec(&stat_processors_live);
			atomic64_inc(&stat_purged_processors);
		}
		spin_unlock_irqrestore(&processors_locks[li], flags);

		if (!(bkt & 63))
			cond_resched();
	}
}

/*
* exit: clean everything related to the tgids in the set.
* Order matters: per-cpu buffers first so that a pending event cannot recreate
* a pair of a process that was just purged.
*/
static void purge_tgids(struct dead_set *set)
{
	unsigned int i;

	if (!set->n)
		return;

	for (i = 0; i < set->n; i++) {
		set->threads[i] = 0;
		set->total[i] = 0;
		set->dropped[i] = 0;
	}

	purge_percpu_buffers(set);
	purge_pair_table(set);
	purge_segments_table(set);
	purge_processors_table(set);

	atomic64_add(set->n, &stat_purged_procs);
	pr_debug("%s: purged %u finished process(es)\n", MODULE_NAME, set->n);

	set->n = 0;
}

/* exit: add tgid to the set if it is dead (uses a small cache per sweep) */
static void sweep_check_tgid(struct dead_set *set, pid_t tgid)
{
	unsigned int slot = (unsigned int)tgid % PURGE_BATCH;

	if (set->n >= PURGE_BATCH)
		return;

	if (!set->cache_valid[slot] || set->cache_tgid[slot] != tgid) {
		set->cache_tgid[slot] = tgid;
		set->cache_dead[slot] = tgid_is_dead(tgid);
		set->cache_valid[slot] = true;
	}

	if (set->cache_dead[slot] && dead_set_index(set, tgid) < 0)
		set->tgid[set->n++] = tgid;
}

/* exit: look for dead processes in the three tables */
static void sweep_collect(struct dead_set *set)
{
	struct processor_count *pc;
	struct segment_pages *sp;
	struct pair_entry *pe;
	unsigned long flags;
	unsigned int bkt;

	memset(set->cache_valid, 0, sizeof(set->cache_valid));

	if (processors_locks) {
		for (bkt = 0;
		     bkt < HASH_SIZE(processors_table) && set->n < PURGE_BATCH;
		     bkt++) {
			unsigned int li = lock_index_for_bucket(bkt);

			spin_lock_irqsave(&processors_locks[li], flags);
			hlist_for_each_entry(pc, &processors_table[bkt], node)
				sweep_check_tgid(set, pc->tgid);
			spin_unlock_irqrestore(&processors_locks[li], flags);
		}
	}

	if (pairs_locks) {
		for (bkt = 0;
		     bkt < HASH_SIZE(pair_table) && set->n < PURGE_BATCH;
		     bkt++) {
			unsigned int li = lock_index_for_bucket(bkt);

			spin_lock(&pairs_locks[li]);
			hlist_for_each_entry(pe, &pair_table[bkt], node)
				sweep_check_tgid(set, pe->key.tgid);
			spin_unlock(&pairs_locks[li]);

			if (!(bkt & 63))
				cond_resched();
		}
	}

	if (segments_locks) {
		for (bkt = 0;
		     bkt < HASH_SIZE(segments_table) && set->n < PURGE_BATCH;
		     bkt++) {
			unsigned int li = lock_index_for_bucket(bkt);

			spin_lock(&segments_locks[li]);
			hlist_for_each_entry(sp, &segments_table[bkt], node)
				sweep_check_tgid(set, sp->tgid);
			spin_unlock(&segments_locks[li]);
		}
	}
}

/* exit: worker of the do_exit kprobe, confirms and purges the requested tgids */
static void process_exit_requests(struct work_struct *work)
{
	struct dead_set *set = &purge_set;
	struct llist_node *node;

	set->n = 0;

	node = llist_reverse_order(llist_del_all(&exit_requests));
	while (node) {
		struct exit_request *req;
		struct llist_node *next = node->next;

		req = llist_entry(node, struct exit_request, node);

		// not dead yet (race): the periodic sweep will catch it later
		if (tgid_is_dead(req->tgid) &&
		    dead_set_index(set, req->tgid) < 0) {
			set->tgid[set->n++] = req->tgid;
			if (set->n == PURGE_BATCH)
				purge_tgids(set);
		}

		deallocation(req);
		node = next;
	}

	purge_tgids(set);
}

/* exit: periodic safety net, finds processes the kprobe could not report */
static void process_exit_sweep(struct work_struct *work)
{
	struct dead_set *set = &purge_set;
	bool full;

	do {
		set->n = 0;
		sweep_collect(set);
		full = set->n == PURGE_BATCH;
		purge_tgids(set);
	} while (full);

	if (pw_wq && exit_sweep_ms)
		queue_delayed_work(pw_wq, &process_work_sweep,
				   msecs_to_jiffies(exit_sweep_ms));
}

// ---------------- garbage collector ----------------

/* gc: true when an entry last touched at 'last' is older than 'stale' ns.
* The coarse clock can be updated by another cpu after 'now' was read, so
* last > now must not underflow. */
static inline bool gc_is_stale(u64 now, u64 last, u64 stale)
{
	return now > last && now - last > stale;
}

/*
* gc: pair_table. Removes count <= ((100 - p) * max_count) / 100.
* It is the complement of process_segments, which only uses
* count >= max_count * p / 100.
*/
static void gc_pair_table(bool pressure)
{
	struct pair_entry *entry;
	struct hlist_node *tmp;
	unsigned int bkt, p;
	u64 max_count = 0, limit, removed = 0;

	if (!pairs_locks)
		return;

	// segments_percentil is 0644 and only validated at init: clamp here
	p = READ_ONCE(segments_percentil);
	p = clamp(p, 10u, 99u);

	// pass A: find max_count
	for (bkt = 0; bkt < HASH_SIZE(pair_table); bkt++) {
		unsigned int li = lock_index_for_bucket(bkt);

		spin_lock(&pairs_locks[li]);
		hlist_for_each_entry(entry, &pair_table[bkt], node) {
			u64 c = atomic64_read(&entry->count);

			if (c > max_count)
				max_count = c;
		}
		spin_unlock(&pairs_locks[li]);

		if (!(bkt & 63))
			cond_resched();
	}

	limit = ((u64)(100 - p) * max_count) / 100;

	if (pressure && !limit)
		limit = 1;

	// counts start at 1, so a zero limit can not match anything
	if (!limit)
		return;

	// pass B: remove
	for (bkt = 0; bkt < HASH_SIZE(pair_table); bkt++) {
		unsigned int li = lock_index_for_bucket(bkt);

		spin_lock(&pairs_locks[li]);
		hlist_for_each_entry_safe(entry, tmp, &pair_table[bkt], node) {
			if ((u64)atomic64_read(&entry->count) > limit)
				continue;

			hash_del(&entry->node);
			deallocation(entry);
			atomic64_dec(&stat_pairs_live);
			removed++;
		}
		spin_unlock(&pairs_locks[li]);

		if (!(bkt & 63))
			cond_resched();
	}

	atomic64_add(removed, &stat_gc_pairs_removed);
}

/* gc: processors_table. Removes entries not updated for gc_stale_ms */
static void gc_processors_table(u64 now, u64 stale)
{
	struct processor_count *entry;
	struct hlist_node *tmp;
	unsigned long flags;
	unsigned int bkt;
	u64 removed = 0;

	if (is_not_active(PROCESS_COUNT) || !processors_locks)
		return;

	for (bkt = 0; bkt < HASH_SIZE(processors_table); bkt++) {
		unsigned int li = lock_index_for_bucket(bkt);

		// the kprobe updates this table with irqs off
		spin_lock_irqsave(&processors_locks[li], flags);
		hlist_for_each_entry_safe(entry, tmp, &processors_table[bkt],
					  node) {
			if (!gc_is_stale(now, entry->last_update_ns, stale))
				continue;

			hash_del(&entry->node);
			deallocation(entry);
			atomic64_dec(&stat_processors_live);
			removed++;
		}
		spin_unlock_irqrestore(&processors_locks[li], flags);

		if (!(bkt & 63))
			cond_resched();
	}

	atomic64_add(removed, &stat_gc_processors_removed);
}

/* gc: segments_table. Removes segments not updated for gc_stale_ms.
* Being loaded or not is NOT a criterion (it would kill every stable segment
* one cycle after its load). */
static void gc_segments_table(u64 now, u64 stale)
{
	struct segment_pages *entry;
	struct hlist_node *tmp;
	unsigned int bkt;
	u64 removed = 0;

	if (is_not_active(SEGMENT_COUNT) || !segments_locks)
		return;

	for (bkt = 0; bkt < HASH_SIZE(segments_table); bkt++) {
		unsigned int li = lock_index_for_bucket(bkt);

		spin_lock(&segments_locks[li]);
		hlist_for_each_entry_safe(entry, tmp, &segments_table[bkt],
					  node) {
			if (!gc_is_stale(now, entry->last_update_ns, stale))
				continue;

			// keeps stat_segments_loaded coherent
			mark_segment_as(entry, false);

			hash_del(&entry->node);
			deallocation(entry->pages);
			deallocation(entry);
			atomic64_dec(&stat_segments_live);
			removed++;
		}
		spin_unlock(&segments_locks[li]);

		if (!(bkt & 63))
			cond_resched();
	}

	atomic64_add(removed, &stat_gc_segments_removed);
}

/* gc: schedule the next periodic run */
static void gc_rearm(void)
{
	unsigned int interval = READ_ONCE(gc_interval_ms);

	if (pw_wq && READ_ONCE(gc_ready) && interval)
		queue_delayed_work(pw_wq, &process_work_gc,
				   msecs_to_jiffies(interval));
}

/* gc: worker, runs periodically or when allocated_bytes exceeds the limit */
static void process_gc(struct work_struct *work)
{
	u64 start = ktime_get_ns();
	u64 stale = (u64)READ_ONCE(gc_stale_ms) * NSEC_PER_MSEC;
	u64 now;

	gc_pair_table(atomic_xchg(&gc_pressure, 0) != 0);

	// read the clock after the (possibly long) pair pass
	now = ktime_get_coarse_ns();
	gc_processors_table(now, stale);
	gc_segments_table(now, stale);

	atomic64_inc(&stat_gc_runs);
	atomic64_set(&stat_gc_last_us, div_u64(ktime_get_ns() - start, 1000));
	atomic64_set(&gc_last_ns, ktime_get_coarse_ns());

	pr_debug("%s: gc done (allocated_bytes=%lu)\n", MODULE_NAME,
		 (unsigned long)atomic_long_read(&allocated_bytes));

	gc_rearm();
}

// ---------------- handles ----------------

/* handles: function to initialize events registration */
static int kp_pre_handler(struct kprobe *p, struct pt_regs *regs);

/* handles: kprobe to detect the end of a process */
static int kp_exit_handler(struct kprobe *p, struct pt_regs *regs);

/* handles: kproble to register access */
static struct kprobe kp_folio_mark = {
	.symbol_name = "folio_mark_accessed",
	.pre_handler = kp_pre_handler,
};

/* handles: kproble to register faults */
static struct kprobe kp_handle_fault = {
	.symbol_name = "handle_mm_fault",
	.pre_handler = kp_pre_handler,
};

static struct kprobe kp_do_exit = {
	.symbol_name = "do_exit",
	.pre_handler = kp_exit_handler,
};

/*
 * handles: register both kprobles
 * Return registration status
 * */
static int register_my_kprobes(int *errors)
{
	int ret;
	ret = register_kprobe(&kp_folio_mark);
	if (ret) {
		pr_warn("%s: failed to register kprobe folio_mark_accessed: %d\n",
			MODULE_NAME, ret);
		*errors |= EKPROBES;
	}
	ret |= register_kprobe(&kp_handle_fault);
	if (ret) {
		pr_warn("%s: failed to register kprobe handle_mm_fault: %d\n",
			MODULE_NAME, ret);
		*errors |= EKPROBES;
	}
	ret |= register_kprobe(&kp_do_exit);
	if (ret) {
		pr_warn("%s: failed to register kprobe handle_mm_fault: %d\n",
			MODULE_NAME, ret);
		*errors |= EKPROBES;
	}
	return ret;
}

/*
 * handles: unregister both of kprobles
 * */
static void unregister_my_kprobes(void)
{
	unregister_kprobe(&kp_folio_mark);
	unregister_kprobe(&kp_handle_fault);
	unregister_kprobe(&kp_do_exit);
}

/* handles: function to initialize events registration */
static int kp_pre_handler(struct kprobe *p, struct pt_regs *regs)
{
#ifdef CONFIG_X86_64
	if (READ_ONCE(cur_state) != WINDOW_ON)
		return 0;

	if (current->flags & (PF_KTHREAD | PF_EXITING))
		return 0;

	if (unlikely(!pcpu_bufs))
		return 0;

	u64 id = 0;
	char type = '-';
	if (p == &kp_folio_mark) {
		if (is_not_active(EVENTS_FILE))
			return 0;

		atomic64_inc(&folio_mark_hits);
		type = ACCESSED;

		struct folio *folio = (struct folio *)regs->di;
		if (folio) {
			unsigned long pfn = folio_pfn(folio);
			id = ID_IS_PFN_FLAG | (u64)pfn;
		}
	} else if (p == &kp_handle_fault) {
		atomic64_inc(&handle_fault_hits);
		type = FAULT;

		unsigned long address = (unsigned long)regs->si;
		id = (u64)(address & PAGE_MASK);
	}

	push_event_to_percpu(id, type);
#endif
	return 0;
}

/*
* handles: called on every do_exit. Must be tiny.
* When the exiting thread is the last live one of its group, queue the tgid so
* the worker confirms (after a grace time) and purges the process data.
* Works in any window state.
*/
static int kp_exit_handler(struct kprobe *p, struct pt_regs *regs)
{
	struct exit_request *req;

	if (current->flags & PF_KTHREAD)
		return 0;

	// not the last thread of the group (racy by design, the sweep covers it)
	if (atomic_read(&current->signal->live) != 1)
		return 0;

	if (!pw_wq)
		return 0;

	req = allocation(sizeof(*req));
	if (!req)
		return 0;

	req->tgid = current->tgid;
	llist_add(&req->node, &exit_requests);
	atomic64_inc(&stat_exit_events);

	// queue_delayed_work keeps the first deadline when already pending
	queue_delayed_work(pw_wq, &process_work_exit,
			   msecs_to_jiffies(EXIT_GRACE_MS));

	return 0;
}

// ---------------- /proc ----------------

/* proc: logic to print /proc file */
static int proc_show(struct seq_file *m, void *v)
{
	struct recent_buf *rb = this_cpu_ptr(pcpu_bufs);

	seq_printf(
		m,
		"# params: on_ms=%u off_ms=%u sample_rate=%u segments_percentil=%u max_segment_size=%u buf_len=%u hash_bits=%u max_report=%u\n",
		on_ms, off_ms, sample_rate, segments_percentil,
		max_segment_size, buf_len, hash_bits, max_report);

	seq_printf(
		m,
		"# features SEGMENT_LOAD_LAZY=%d SEGMENT_LOAD_INSTANT=%d SEGMENT_COUNT=%d PROCESS_COUNT=%d EVENTS_DELAYED=%d EVENTS_FILLED=%d EVENTS_FILE=%d\n",
		is_active(SEGMENT_LOAD_LAZY), is_active(SEGMENT_LOAD_INSTANT),
		is_active(SEGMENT_COUNT), is_active(PROCESS_COUNT),
		is_active(EVENTS_DELAYED), is_active(EVENTS_FILLED),
		is_active(EVENTS_FILE));

	seq_printf(m, "# mem allocated_bytes=%llu allocated_objects=%llu\n",
		   (unsigned long long)atomic_long_read(&allocated_bytes),
		   (unsigned long long)atomic_long_read(&allocated_count));

	seq_printf(
		m,
		"# stats events=%lld dropped=%lld pairs=%lld state=%d (0=off 1=on 2=lock)\n",
		(long long)atomic64_read(&stat_events),
		(long long)atomic64_read(&stat_dropped),
		(long long)atomic64_read(&stat_pairs), cur_state);

	seq_printf(m, "# this cpu buffer: head=%d count=%d\n", rb->head,
		   rb->count);

	seq_printf(m, "# kprobes: folio_mark=%lld handle_fault=%lld\n",
		   (long long)atomic64_read(&folio_mark_hits),
		   (long long)atomic64_read(&handle_fault_hits));

	seq_printf(m, "# segments segments_count=%lld segments_loaded=%lld\n",
		   (long long)atomic64_read(&stat_segments),
		   (long long)atomic64_read(&stat_segments_loaded));

	struct processor_count *entryp;
	unsigned int bkt;
	seq_printf(m, "# process\n");
	hash_for_each(processors_table, bkt, entryp, node) {
		seq_printf(m, "pid=%i tgid=%i total=%lld dropped=%lld\n",
			   (unsigned int)entryp->pid,
			   (unsigned int)entryp->tgid,
			   (long long)atomic64_read(&entryp->total),
			   (long long)atomic64_read(&entryp->dropped));
	}

	// entries can now be removed: walk each bucket under its lock
	for (bkt = 0; processors_locks && bkt < HASH_SIZE(processors_table);
	     bkt++) {
		unsigned long flags;
		spinlock_t *lock =
			&processors_locks[lock_index_for_bucket(bkt)];

		spin_lock_irqsave(lock, flags);
		hlist_for_each_entry(entryp, &processors_table[bkt], node) {
			seq_printf(m,
				   "pid=%i tgid=%i total=%lld dropped=%lld\n",
				   (unsigned int)entryp->pid,
				   (unsigned int)entryp->tgid,
				   (long long)atomic64_read(&entryp->total),
				   (long long)atomic64_read(&entryp->dropped));
		}
		spin_unlock_irqrestore(lock, flags);
	}

	// new sections, always after the original ones
	seq_printf(m, "# live pairs=%lld processors=%lld segments=%lld\n",
		   (long long)atomic64_read(&stat_pairs_live),
		   (long long)atomic64_read(&stat_processors_live),
		   (long long)atomic64_read(&stat_segments_live));

	seq_printf(
		m,
		"# exit exit_events=%lld purged_procs=%lld purged_pairs=%lld purged_segments=%lld purged_processors=%lld purged_events=%lld\n",
		(long long)atomic64_read(&stat_exit_events),
		(long long)atomic64_read(&stat_purged_procs),
		(long long)atomic64_read(&stat_purged_pairs),
		(long long)atomic64_read(&stat_purged_segments),
		(long long)atomic64_read(&stat_purged_processors),
		(long long)atomic64_read(&stat_purged_events));

	return 0;
}

/* proc: logic open /proc file */
static int proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, proc_show, NULL);
}

/* proc: register /proc struct */
static const struct proc_ops proc_fops = {
	.proc_open = proc_open,
	.proc_read = seq_read,
	.proc_lseek = seq_lseek,
	.proc_release = single_release,
};

// ---------------- module ----------------

// params

/* module: validate features active values */
static void verify_features(void)
{
	if (is_active(EVENTS_DELAYED) && is_active(EVENTS_FILLED)) {
		pr_warn("%s: EVENTS_DELAYED and EVENTS_FILLED feature can't be active together, using EVENTS_FILLED",
			MODULE_NAME);
		active &= ~EVENTS_DELAYED;
	}

	if (is_not_active(EVENTS_DELAYED) && is_not_active(EVENTS_FILLED)) {
		pr_warn("%s: EVENTS_DELAYED and EVENTS_FILLED feature are disactive, using EVENTS_FILLED",
			MODULE_NAME);
		active |= EVENTS_FILLED;
	}

	if (is_active(SEGMENT_LOAD_LAZY | SEGMENT_LOAD_INSTANT) &&
	    is_not_active(SEGMENT_COUNT)) {
		pr_warn("%s: forcing SEGMENT_COUNT feature because SEGMENT_LOAD_* is active\n",
			MODULE_NAME);
		active |= SEGMENT_COUNT;
	}
}

/* module: validate params values */
static void verify_params(void)
{
	if (on_ms < 100) {
		on_ms = max(on_ms, 100);

		pr_warn("%s: 'on_ms' value is invalid, setupping on_ms=%d\n",
			MODULE_NAME, on_ms);
	}

	if (sample_rate <= 1) {
		pr_warn("%s: 'sample_rate' value is invalid, setupping sample_rate=2\n",
			MODULE_NAME);
		sample_rate = 2;
	}

	if (buf_len < 128 || buf_len > 4096) {
		buf_len = max(buf_len, 128);
		buf_len = min(buf_len, 4096);

		pr_warn("%s: 'buf_len' value is invalid, setupping buf_len=%d\n",
			MODULE_NAME, buf_len);
	}

	if (instant_cooldown_ms < 0 || instant_cooldown_ms > 60000) {
		instant_cooldown_ms = max(instant_cooldown_ms, 0);
		instant_cooldown_ms = min(instant_cooldown_ms, 60000);

		pr_warn("%s: 'instant_cooldown_ms' value is invalid, setupping instant_cooldown_ms=%lu\n",
			MODULE_NAME, instant_cooldown_ms);
	}

	if (segments_percentil < 10 || segments_percentil > 99) {
		segments_percentil = max(segments_percentil, 10);
		segments_percentil = min(segments_percentil, 99);

		pr_warn("%s: 'segments_percentil' value is invalid, setupping segments_percentil=%d\n",
			MODULE_NAME, segments_percentil);
	}

	if (max_segment_size < 10 || max_segment_size > 2048) {
		max_segment_size = max(max_segment_size, 10);
		max_segment_size = min(max_segment_size, 2048);

		pr_warn("%s: 'max_segment_size' value is invalid, setupping max_segment_size=%d\n",
			MODULE_NAME, max_segment_size);
	}

	if (max_report < 100 || max_report > 30000) {
		max_report = max(max_report, 100);
		max_report = min(max_report, 30000);

		pr_warn("%s: 'max_report' value is invalid, setupping max_report=%d\n",
			MODULE_NAME, max_report);
	}

	// 0 disables the sweep, otherwise keep it in a sane range
	if (exit_sweep_ms && (exit_sweep_ms < 500 || exit_sweep_ms > 600000)) {
		exit_sweep_ms = max(exit_sweep_ms, 500u);
		exit_sweep_ms = min(exit_sweep_ms, 600000u);

		pr_warn("%s: 'exit_sweep_ms' value is invalid, setupping exit_sweep_ms=%u\n",
			MODULE_NAME, exit_sweep_ms);
	}

	// GC params are 0644: they are read again on every run, but
	// validated here at load time (gc_interval_ms=0 disables the periodic run)
	if (gc_interval_ms &&
	    (gc_interval_ms < 100 || gc_interval_ms > 3600000)) {
		gc_interval_ms = max(gc_interval_ms, 100u);
		gc_interval_ms = min(gc_interval_ms, 3600000u);

		pr_warn("%s: 'gc_interval_ms' value is invalid, setupping gc_interval_ms=%u\n",
			MODULE_NAME, gc_interval_ms);
	}

	if (gc_min_gap_ms < 100 || gc_min_gap_ms > 600000) {
		gc_min_gap_ms = max(gc_min_gap_ms, 100u);
		gc_min_gap_ms = min(gc_min_gap_ms, 600000u);

		pr_warn("%s: 'gc_min_gap_ms' value is invalid, setupping gc_min_gap_ms=%u\n",
			MODULE_NAME, gc_min_gap_ms);
	}

	if (gc_stale_ms < 1000 || gc_stale_ms > 3600000) {
		gc_stale_ms = max(gc_stale_ms, 1000u);
		gc_stale_ms = min(gc_stale_ms, 3600000u);

		pr_warn("%s: 'gc_stale_ms' value is invalid, setupping gc_stale_ms=%u\n",
			MODULE_NAME, gc_stale_ms);
	}
}

// allocations

/* module: initialize hashtables */
static void init_hashtables(void)
{
	// init hash table with chosen bits
	hash_init(pair_table);
	hash_init(processors_table);
	hash_init(segments_table);
}

/* module: alloc buffers and locks */
static int alloc_dependencies(int *errors)
{
	// allocate bucket locks using number of buckets
	init_bucket_locks(1u << hash_bits);
	if (bucket_lock_count == 1) {
		pr_err("%s: failed to alloc bucket locks: %d\n", MODULE_NAME,
		       -ENOMEM);
		*errors |= ELOCKS;
		return -ENOMEM;
	}

	// allocate per-cpu buffers
	int ret = alloc_percpu_buffers(buf_len);
	if (ret) {
		pr_err("%s: failed to alloc per-cpu buffers: %d\n", MODULE_NAME,
		       ret);
		*errors |= EBUFFERS;
		return ret;
	}

	heap.data = aallocation(max_report, sizeof(struct heap_pair_entry));
	if (!heap.data) {
		pr_err("%s: failed to create heap list\n", MODULE_NAME);
		*errors |= EMIN_HEAP;
		return -ENOMEM;
	}
	min_heap_init_inline(&heap, heap.data, max_report);

	return 0;
}

/* module: initialize queue and workers */
static int start_workers(int *errors)
{
	// create workqueue and init work
	pw_wq = create_singlethread_workqueue("page_window_rate_wq");
	if (!pw_wq) {
		pr_err("%s: failed to create workqueue\n", MODULE_NAME);
		*errors |= EQUEUE_WORK;
		return -ENOMEM;
	}

	INIT_DELAYED_WORK(&process_work_events_delayed, process_events_fn);
	INIT_WORK(&process_work_events_filled, process_events);
	INIT_WORK(&process_work_segments, process_segments);
	INIT_WORK(&process_work_load_segment, process_load_segment);
	INIT_DELAYED_WORK(&process_work_exit, process_exit_requests);
	INIT_DELAYED_WORK(&process_work_sweep, process_exit_sweep);
	INIT_DELAYED_WORK(&process_work_gc, process_gc);

	if (!process_work_events_delayed.work.func ||
	    !process_work_events_filled.func || !process_work_segments.func ||
	    !process_work_load_segment.func || !process_work_exit.work.func ||
	    !process_work_sweep.work.func || !process_work_gc.work.func) {
		pr_err("%s: failed create workers\n", MODULE_NAME);
		*errors |= EWORKERS;
		return 1;
	}

	if (is_active(EVENTS_DELAYED))
		schedule_processing(process_interval_ms);

	if (exit_sweep_ms)
		queue_delayed_work(pw_wq, &process_work_sweep,
				   msecs_to_jiffies(exit_sweep_ms));

	gc_limit_eff =
		gc_limit_bytes ?
			gc_limit_bytes :
			(unsigned long)atomic_long_read(&allocated_bytes) +
				GC_AUTO_MARGIN;
	atomic64_set(&gc_last_ns, 0);
	WRITE_ONCE(gc_ready, true);
	gc_rearm();

	return 0;
}

// window

/* module: register time to toggle window status */
static enum hrtimer_restart window_timer_cb(struct hrtimer *timer)
{
	// toggle state
	if (cur_state == WINDOW_OFF) {
		// turn ON: start on timer and set state
		cur_state = WINDOW_ON;
		pr_debug("%s: window ON\n", MODULE_NAME);

		// start timer for ON duration: rearm for ON -> OFF
		hrtimer_forward_now(timer, kt_on);
		return HRTIMER_RESTART;
	} else {
		// turning OFF: schedule processing job and set state
		cur_state = WINDOW_OFF;
		pr_debug("%s: window OFF\n", MODULE_NAME);

		if (pw_wq)
			queue_work(pw_wq, &process_work_segments);

		// rearm for OFF duration
		if (off_ms <= 0) {
			cur_state = WINDOW_ON;
			hrtimer_forward_now(timer, kt_on);
		} else {
			hrtimer_forward_now(timer, kt_off);
		}

		return HRTIMER_RESTART;
	}
}

/* module: initialilze window timer */
static int init_window_timer(int *errors)
{
	hrtimer_setup(&window_timer, window_timer_cb, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);

	if (!window_timer.function) {
		*errors |= EWINDOW;
		return 1;
	}

	kt_on = ms_to_ktime(on_ms);
	kt_off = ms_to_ktime(off_ms);

	cur_state = WINDOW_ON;
	hrtimer_start(&window_timer, kt_on, HRTIMER_MODE_REL);

	return 0;
}

// errors

/* module: handle possible errors and return final result */
static int handle_errors(int errors, int *returns)
{
	if (!errors)
		return 0;

	errors >>= 1;
	// has some error after ELOCK so free locks
	if (errors) {
		free_bucket_locks();
	}

	errors >>= 1;
	// has some error after EBUFFERS so free buffers
	if (errors) {
		free_percpu_buffers();
	}

	errors >>= 1;
	// has some error after EMIN_HEAP so free heap
	if (errors) {
		deallocation(heap.data);
		heap.data = NULL;
		heap.nr = 0;
		heap.size = 0;
	}

	errors >>= 1;
	// has some error after EQUEUE_WORK so destroy workqueue
	if (errors) {
		destroy_workqueue(pw_wq);
		pw_wq = NULL;
	}

	errors >>= 1;
	// has some error after EWORKERS so cancel workers
	if (errors) {
		cancel_delayed_work_sync(&process_work_exit);
		cancel_delayed_work_sync(&process_work_sweep);
		WRITE_ONCE(gc_ready, false);
		cancel_delayed_work_sync(&process_work_gc);
		cancel_delayed_work_sync(&process_work_events_delayed);
		cancel_work_sync(&process_work_events_filled);
		cancel_work_sync(&process_work_segments);
		cancel_work_sync(&process_work_load_segment);
	}

	errors >>= 1;
	// has some error after EKPROBES so cancel timer
	if (errors) {
		hrtimer_cancel(&window_timer);
	}

	unregister_my_kprobes();

	free_load_requests();
	free_pair_table();
	free_processors_table();
	free_segments_table();
	free_anchor_filter();

	for (int i = 0; i < 7; i++)
		if (returns[i])
			return returns[i];

	return 1;
}

// ---------------- init / exit ----------------
static int __init pw_init(void)
{
	int errors = 0;
	int ret[7] = { 0 };

	verify_features();
	verify_params();

	pr_info("%s: init (on_ms=%u off_ms=%u sample_rate=%u segments_percentil=%u max_segment_size=%u buf_len=%u hash_bits=%u max_report=%u)\n",
		MODULE_NAME, on_ms, off_ms, sample_rate, segments_percentil,
		max_segment_size, buf_len, hash_bits, max_report);

	pr_info("%s: features actived (SEGMENT_LOAD_LAZY=%d SEGMENT_LOAD_INSTANT=%d SEGMENT_COUNT=%d PROCESS_COUNT=%d EVENTS_DELAYED=%d EVENTS_FILLED=%d EVENTS_FILE=%d)\n",
		MODULE_NAME, is_active(SEGMENT_LOAD_LAZY),
		is_active(SEGMENT_LOAD_INSTANT), is_active(SEGMENT_COUNT),
		is_active(PROCESS_COUNT), is_active(EVENTS_DELAYED),
		is_active(EVENTS_FILLED), is_active(EVENTS_FILE));

	init_hashtables();

	ret[0] = alloc_dependencies(&errors);

	alloc_anchor_filter();

	ret[1] = start_workers(&errors);

	if (open_events_file() != 0) {
		pr_warn("%s: failed to open events file\n", MODULE_NAME);
	}

	// create proc
	proc_entry = proc_create(PROC_NAME, 0444, NULL, &proc_fops);
	if (!proc_entry) {
		pr_warn("%s: failed to create /proc/%s\n", MODULE_NAME,
			PROC_NAME);
	}

	ret[2] = register_my_kprobes(&errors);

	ret[3] = init_window_timer(&errors);

	return handle_errors(errors, ret);
}

static void __exit pw_exit(void)
{
	pr_info("%s: unloading module\n", MODULE_NAME);
	pr_info("%s: mem allocated_bytes=%llu allocated_objects=%llu\n",
		MODULE_NAME,
		(unsigned long long)atomic_long_read(&allocated_bytes),
		(unsigned long long)atomic_long_read(&allocated_count));

	// stop timer
	if (window_timer.function)
		hrtimer_cancel(&window_timer);

	// unregister kprobes
	unregister_my_kprobes();

	// cancel work and destroy wq
	if (pw_wq) {
		cancel_delayed_work_sync(&process_work_exit);
		cancel_delayed_work_sync(&process_work_sweep);
		WRITE_ONCE(gc_ready, false);
		cancel_delayed_work_sync(&process_work_gc);
		cancel_delayed_work_sync(&process_work_events_delayed);
		cancel_work_sync(&process_work_events_filled);
		cancel_work_sync(&process_work_segments);
		cancel_work_sync(&process_work_load_segment);

		destroy_workqueue(pw_wq);
		pw_wq = NULL;
	}

	close_events_file();

	// remove proc entry
	if (proc_entry) {
		proc_remove(proc_entry);
		proc_entry = NULL;
	}

	deallocation(heap.data);
	heap.data = NULL;
	heap.nr = 0;
	heap.size = 0;

	free_load_requests();

	free_exit_requests();

	// free tables
	free_pair_table();
	free_processors_table();
	free_segments_table();

	// free per-cpu buffers
	free_percpu_buffers();

	free_anchor_filter();

	// free locks
	free_bucket_locks();

	pr_info("%s: mem freeded allocated_bytes=%llu allocated_objects=%llu\n",
		MODULE_NAME,
		(unsigned long long)atomic_long_read(&allocated_bytes),
		(unsigned long long)atomic_long_read(&allocated_count));
	pr_info("%s: module unloaded\n", MODULE_NAME);
}

module_init(pw_init);
module_exit(pw_exit);
