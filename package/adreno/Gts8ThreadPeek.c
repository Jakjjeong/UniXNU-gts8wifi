/*
 * gts8 gpu report: where the threads of one process wait (osfmk internals, compiled with the osfmk recipe).
 * For each thread of the first task whose process is named `name`: its scheduler state, its continuation (a thread that blocked
 * with one) or else the return addresses of its kernel stack's first frames, all unslid, and its user PC. Threads with the same
 * kernel place are counted on one entry. The text goes to `out`.
 */
#include <kern/thread.h>
#include <kern/task.h>
#include <kern/processor.h>
#include <kern/locks.h>
#include <mach/vm_param.h>
#include <vm/vm_shared_region.h>
#include <vm/vm_map.h>
#include <vm/vm_object.h>
#include <vm/vm_protos.h>
#include <vm/vm_kern.h>
#include <arm/thread.h>
#include <kern/misc_protos.h>
#include <string.h>

extern lck_mtx_t tasks_threads_lock;
extern char *proc_name_address(void *p);

struct gts8_peek_entry {uint64_t k[3]; uint64_t user; uint32_t state, count;};

static uint64_t unslid(uint64_t v) {return v ? (uint64_t)VM_KERNEL_UNSLIDE(v) : 0;}

static int kernel_address(uint64_t v) {return v >= VM_MIN_KERNEL_ADDRESS && v < VM_MAX_KERNEL_ADDRESS;}

static void kernel_frames(thread_t th, uint64_t k[3])
{
	k[0] = k[1] = k[2] = 0;
	if (th->continuation) {
		k[0] = unslid((uint64_t)th->continuation);
		return;
	}
	const arm_kernel_context_t *ctx = (const arm_kernel_context_t *)th->machine.kstackptr;
	if (!ctx || !kernel_address((uint64_t)ctx)) {
		return;
	}
	k[0] = unslid(ctx->ss.lr);
	uint64_t fp = ctx->ss.fp;
	const uint64_t top = (uint64_t)ctx + sizeof(*ctx), bottom = (uint64_t)ctx - kernel_stack_size;
	for (int i = 1; i < 3 && fp > bottom && fp < top && !(fp & 7); ++i) {
		const uint64_t *frame = (const uint64_t *)fp;
		k[i] = unslid(frame[1]);
		fp = frame[0];
	}
}

void gts8_peek_threads(const char *name, char *out, size_t size)
{
	struct gts8_peek_entry entries[12] = {};
	unsigned used = 0, threads = 0;
	uint64_t slide = 0;
	if (!out || !size) {
		return;
	}
	out[0] = 0;
	lck_mtx_lock(&tasks_threads_lock);
	task_t task;
	queue_iterate(&tasks, task, task_t, tasks) {
		void *proc = get_bsdtask_info(task);
		const char *pname = proc ? proc_name_address(proc) : NULL;
		if (!pname || strncmp(pname, name, 16)) {
			continue;
		}
		if (task->shared_region) {
			slide = task->shared_region->sr_slide;
		}
		thread_t th;
		queue_iterate(&task->threads, th, thread_t, task_threads) {
			++threads;
			uint64_t k[3];
			kernel_frames(th, k);
			uint64_t user = 0;
			if (th->machine.upcb) {
				user = get_saved_state_pc(th->machine.upcb);
			}
			unsigned i = 0;
			for (; i < used; ++i) {
				if (entries[i].k[0] == k[0] && entries[i].k[1] == k[1]) {
					break;
				}
			}
			if (i == used) {
				if (used == 12) {
					continue;
				}
				++used;
				entries[i].k[0] = k[0]; entries[i].k[1] = k[1]; entries[i].k[2] = k[2];
				entries[i].user = user; entries[i].state = (uint32_t)th->state;
			}
			entries[i].count++;
		}
		break;
	}
	lck_mtx_unlock(&tasks_threads_lock);
	size_t n = (size_t)snprintf(out, size, "%s t%u sl%llx: ", name, threads, (unsigned long long)slide);
	for (unsigned i = 0; i < used && n < size; ++i) {
		n += (size_t)snprintf(out + n, size - n, "%ux s%x %llx/%llx/%llx u%llx; ", entries[i].count, entries[i].state,
		    (unsigned long long)entries[i].k[0], (unsigned long long)entries[i].k[1], (unsigned long long)entries[i].k[2],
		    (unsigned long long)entries[i].user);
	}
}

/* Names user address `a` of `map`: the file and offset of the vnode under the map entry ("dsc+" an unslid shared-cache address). */
static size_t name_user(vm_map_t map, uint64_t a, uint64_t slide, char *out, size_t size)
{
	vm_map_entry_t entry;
	size_t n = 0;
	vm_map_lock_read(map);
	if (!vm_map_lookup_entry(map, (vm_map_offset_t)a, &entry)) {
		vm_map_unlock_read(map);
		return (size_t)snprintf(out, size, "?%llx ", (unsigned long long)a);
	}
	if (entry->is_sub_map) {
		vm_map_unlock_read(map);
		return (size_t)snprintf(out, size, "dsc+%llx ", (unsigned long long)(a - slide));
	}
	vm_object_t object = VME_OBJECT(entry);
	vm_object_offset_t offset = VME_OFFSET(entry) + (a - entry->vme_start);
	while (object && object->shadow) {
		offset += object->vo_shadow_offset;
		object = object->shadow;
	}
	char path[8], file[48];
	boolean_t truncated = FALSE;
	file[0] = 0;
	if (object && !object->internal && object->pager &&
	    vnode_pager_get_object_name(object->pager, path, sizeof path, file, sizeof file, &truncated) == KERN_SUCCESS) {
		file[sizeof file - 1] = 0;
		n = (size_t)snprintf(out, size, "%.24s+%llx ", file, (unsigned long long)offset);
	} else {
		n = (size_t)snprintf(out, size, "anon+%llx ", (unsigned long long)(a - entry->vme_start));
	}
	vm_map_unlock_read(map);
	return n;
}

/* The user frames of the first `want` threads of task `name` that are not waiting: pc, lr, then the frame-pointer chain. */
void gts8_peek_user(const char *name, unsigned want, char *out, size_t size)
{
	struct {uint64_t pc, lr, fp;} regs[4] = {};
	unsigned got = 0;
	uint64_t slide = 0;
	task_t found = TASK_NULL;
	if (!out || !size) {
		return;
	}
	out[0] = 0;
	if (want > 4) {
		want = 4;
	}
	lck_mtx_lock(&tasks_threads_lock);
	task_t task;
	queue_iterate(&tasks, task, task_t, tasks) {
		void *proc = get_bsdtask_info(task);
		const char *pname = proc ? proc_name_address(proc) : NULL;
		if (!pname || strncmp(pname, name, 16)) {
			continue;
		}
		if (task->shared_region) {
			slide = task->shared_region->sr_slide;
		}
		thread_t th;
		queue_iterate(&task->threads, th, thread_t, task_threads) {
			/* The first threads in creation order (the main thread first), waiting or not. */
			if (got >= want || !th->machine.upcb) {
				continue;
			}
			regs[got].pc = get_saved_state_pc(th->machine.upcb);
			regs[got].lr = get_saved_state_lr(th->machine.upcb);
			regs[got].fp = get_saved_state_fp(th->machine.upcb);
			++got;
		}
		task_reference(task);
		found = task;
		break;
	}
	lck_mtx_unlock(&tasks_threads_lock);
	if (!found) {
		return;
	}
	size_t n = 0;
	for (unsigned t = 0; t < got && n < size; ++t) {
		n += (size_t)snprintf(out + n, size - n, "[%u] ", t);
		n += name_user(found->map, regs[t].pc, slide, out + n, size - n);
		n += name_user(found->map, regs[t].lr, slide, out + n, size - n);
		uint64_t fp = regs[t].fp;
		for (int i = 0; i < 6 && fp && !(fp & 7) && n < size; ++i) {
			uint64_t frame[2] = {};
			if (copyinmap(found->map, (vm_map_offset_t)fp, frame, sizeof frame) != KERN_SUCCESS || !frame[1]) {
				break;
			}
			n += name_user(found->map, frame[1] & 0x0000000fffffffffULL, slide, out + n, size - n);
			if (frame[0] <= fp) {
				break;
			}
			fp = frame[0];
		}
	}
	task_deallocate(found);
}

#include <kern/recount.h>
#include <kern/clock.h>
extern task_t kernel_task;

/* Who uses the CPUs: what each processor runs now, the tasks with the most CPU time (live threads), and the kernel threads with the most. */
void gts8_peek_cpu(char *out, size_t size)
{
	struct {task_t task; uint64_t mach; uint32_t run;} top[6] = {};
	struct {uint64_t k, mach;} kt[4] = {};
	size_t n = 0;
	if (!out || !size) {
		return;
	}
	out[0] = 0;
	for (int i = 0; i < 8 && n < size; ++i) {
		processor_t p = processor_array[i];
		thread_t th = p ? p->active_thread : THREAD_NULL;
		if (!th) {
			continue;
		}
		task_t t = get_threadtask(th);
		const char *pn = NULL;
		if (t && t != kernel_task) {
			void *proc = get_bsdtask_info(t);
			pn = proc ? proc_name_address(proc) : NULL;
		}
		n += (size_t)snprintf(out + n, size - n, "c%d %.12s%s ", i, pn ? pn : "k", (th->state & TH_IDLE) ? "(idle)" : "");
	}
	lck_mtx_lock(&tasks_threads_lock);
	task_t task;
	queue_iterate(&tasks, task, task_t, tasks) {
		uint64_t sum = 0;
		uint32_t run = 0;
		thread_t th;
		queue_iterate(&task->threads, th, thread_t, task_threads) {
			if (th->state & TH_IDLE) {
				continue;
			}
			const uint64_t m = recount_thread_time_mach(th);
			sum += m;
			if ((th->state & TH_RUN) && !(th->state & TH_WAIT)) {
				++run;
			}
			if (task == kernel_task && !(th->bound_processor && th->sched_pri == 0)) {
				int at = -1;
				for (int k = 0; k < 4; ++k) {
					if (at < 0 || kt[k].mach < kt[at].mach) {
						at = k;
					}
				}
				if (m > kt[at].mach) {
					kt[at].mach = m;
					kt[at].k = th->continuation ? unslid((uint64_t)th->continuation) : 0;
				}
			}
		}
		int at = 0;
		for (int k = 1; k < 6; ++k) {
			if (top[k].mach < top[at].mach) {
				at = k;
			}
		}
		if (sum > top[at].mach) {
			top[at].task = task;
			top[at].mach = sum;
			top[at].run = run;
		}
	}
	for (int k = 0; k < 6 && n < size; ++k) {
		if (!top[k].task) {
			continue;
		}
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(top[k].mach, &ns);
		void *proc = top[k].task == kernel_task ? NULL : get_bsdtask_info(top[k].task);
		const char *pn = proc ? proc_name_address(proc) : "kernel";
		n += (size_t)snprintf(out + n, size - n, "| %.14s %llums r%u ", pn, (unsigned long long)(ns / 1000000), top[k].run);
	}
	lck_mtx_unlock(&tasks_threads_lock);
	for (int k = 0; k < 4 && n < size; ++k) {
		uint64_t ns = 0;
		absolutetime_to_nanoseconds(kt[k].mach, &ns);
		n += (size_t)snprintf(out + n, size - n, "| kt %llx %llums ", (unsigned long long)kt[k].k, (unsigned long long)(ns / 1000000));
	}
}
