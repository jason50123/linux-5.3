#include <linux/kernel.h>
#include <linux/slab.h>
#include <linux/iocontext.h>
#include <linux/gfp.h>
#include <linux/sched.h>
#include <linux/types.h>
#include <linux/atomic.h>
#include <asm/current.h>
#include <linux/d2fq.h>
#include <linux/blkdev.h>
#include <linux/blk-mq.h>
#include <linux/jiffies.h> /* Taget */
#include <linux/nvme.h>
#include <linux/list.h>
#include <linux/workqueue.h>
#include <linux/m5ops.h>

#include "blk-mq.h"
#include "d2fq.h"

#include "gholder.h"

#ifdef CONFIG_IOSCHED_D2FQ

#define D2FQ_CLS_WGHT_MIN	3		/* around 20KB based on weight 1 flow*/
#define D2FQ_CLS_WGHT_MAX	256		/* around 20KB based on weight 1 flow*/

unsigned int sysctl_d2fq_read_weight = 1;	/* read weight */
unsigned int sysctl_d2fq_write_weight = 1;	/* write weight */

/*
 * D2FQ Threshold 參數說明：
 * - sysctl_d2fq_thrsh: τl 的基準值（KB），weight=8 時的 threshold
 * - 實際 τl（KB）= sysctl_d2fq_thrsh * weight / 8
 * - 實際 threshold（virtual units）= τl * vt_unit
 *
 * 原本 8192 太大，導致 gap 很難跨過 threshold，幾乎全進 HIGH
 * 改為 1024（1MB for weight=8）讓分流更快發生
 */
unsigned int sysctl_d2fq_thrsh = 1024;		/* 1MB (降低讓 MED/LOW 更快觸發) */
int sysctl_d2fq_force_prio = -1;	/* -1: fixed-by-weight, >=1: force all */
unsigned int sysctl_d2fq_cls_base = D2FQ_CLS_WGHT_MIN;		/* class base weight */
         int        next_cap_weight = 0;
/*
 * md_ratio: 控制 HIGH/MEDIUM 的分界
 * - md_range = thrsh * (100 - md_ratio) / 100
 * - md_ratio=50 → md_range = thrsh/2 (論文默認)
 * - md_ratio=80 → md_range = thrsh*0.2 (讓 HIGH 區間縮小，MEDIUM 更容易觸發)
 */
int sysctl_d2fq_md_ratio = 80;		/* 80% → HIGH 區間縮小為 0.2*thrsh */

unsigned int sysctl_d2fq_di_period = 50;	/* criteria for deceptive idlenss */
						/* 1=0.004(sec) 25=0.1(sec) 50=0.2(sec) */

unsigned int sysctl_d2fq_dw_en = 0; 		/* dynamic weight change enable */
unsigned int sysctl_d2fq_dw_period = 50;	/* dynamic weight change period 1 = 1/250 (sec) */
						/*  1=0.004(sec) 25=0.1(sec) 50=0.2(sec) */
#define GRP_L		1

struct d2fq_global_data {
	struct request_queue	*q;
	struct list_head 	dd_list;
	struct timer_list 	timer;		/* weight setting */
	struct timer_list 	rs_timer;	/* reset timer */
	union global_holder 	gh;
	atomic_t nr_flows;
	atomic_t nr_active_flows;

	struct workqueue_struct *d2fq_workqueue;
	struct work_struct set_work;
} __attribute__ ((aligned(64)));

struct d2fq_data {
	atomic64_t	lvt;			/* local virtual time */
	atomic64_t	lvt_last;		/* accounted virtual time on last period */

	atomic_t	pws_cnt_h; 		/* priority weight timeslice */
	atomic_t	pws_cnt_m;
	atomic_t	pws_cnt_l;

	atomic_t	ir_cnt;			/* inflight requset counter */

#ifdef CONFIG_IOSCHED_D2FQ_VERBOSE
	atomic_t	cnt_h;			/* count # of request sent to each class */
	atomic_t	cnt_m;
	atomic_t	cnt_l;
#endif
	struct timer_list 	di_timer;	/* deceptive idleness */
	bool active;

	int		pid;
	bool		exit_flag;

	unsigned	weight;
	unsigned	vt_unit;

	int 		slwdwn;
	struct list_head 	ddlist;

	struct d2fq_global_data	*dgd;
}__attribute__ ((aligned(64)));

ssize_t queue_d2fq_en_show(struct request_queue *q, char *page)
{
	return sprintf(page, "%u\n", q->d2fq_en);
}

ssize_t queue_d2fq_en_store(struct request_queue *q, const char *page,
				  size_t count)
{
	unsigned int val;
	int err, ret;

	err = kstrtou32(page, 10, &val);
	if (err || !(val == 0 || val == 1))
		return -EINVAL;

	if (val == 0) {
		sysctl_d2fq_cls_base = 0;
	} else if (val == 1) {
		sysctl_d2fq_cls_base = 3;
	}

	ret = q->mq_ops->set_weight(q->queue_hw_ctx[1], sysctl_d2fq_cls_base);

	if (ret < 0) {
		sysctl_d2fq_cls_base = 0;
		q->d2fq_en = false;
		printk(KERN_INFO "d2fq: current system fail to build wrr queues");
	} else {
		q->d2fq_en = val;
	}

	{
		char m5_msg[128];
		snprintf(m5_msg, sizeof(m5_msg), "D2FQ_SYSFS: Enable=%u ClsBase=%u SetWeightRet=%d", 
			q->d2fq_en, sysctl_d2fq_cls_base, ret);
		m5_print(m5_msg, strlen(m5_msg));
	}

	return count;
}

void d2fq_call_set_weight(struct work_struct *work)
{
	struct d2fq_global_data *dgd;

	dgd = container_of(work, struct d2fq_global_data, set_work);

	sysctl_d2fq_cls_base = next_cap_weight;
	if (dgd->q->mq_ops->set_weight)
		dgd->q->mq_ops->set_weight(dgd->q->queue_hw_ctx[1], sysctl_d2fq_cls_base);
	next_cap_weight = 0;
}

static void d2fq_timer_fn(struct timer_list *t)
{
	struct d2fq_global_data *dgd = from_timer(dgd, t, timer);
	struct d2fq_data *dd;
	/* check low class usage for time slice */
	u64 max_vt = 0, max_usage_chk = 0;
	u64 min_vt = U64_MAX;
	int min_id;

	u64 max_per_vt = 0, min_per_vt = U64_MAX;

	u64 FAIR_THRSH = 2*(u64)sysctl_d2fq_thrsh;
	u64 pws_cnt_h, pws_cnt_m, pws_cnt_l, pws_cnt_t;
	u64 lvt, lvt_last;
	u64 slwdwn, max_slwdwn = 0;

	u32 l_wght, m_wght, h_wght, base;

	if (unlikely(sysctl_d2fq_dw_en == 0))
		return;

	if (unlikely(next_cap_weight != 0))
		return;

	l_wght = 256 / sysctl_d2fq_cls_base;
	base = int_sqrt(sysctl_d2fq_cls_base);
	if (sysctl_d2fq_cls_base > base*base)
		base++;
	m_wght = l_wght * base;
	h_wght = l_wght * sysctl_d2fq_cls_base;

	/* calculate slowdown for each queue */
	list_for_each_entry(dd, &dgd->dd_list, ddlist) {

		pws_cnt_h 	= atomic_xchg(&dd->pws_cnt_h, 0);
		pws_cnt_m 	= atomic_xchg(&dd->pws_cnt_m, 0);
		pws_cnt_l 	= atomic_xchg(&dd->pws_cnt_l, 0);
		pws_cnt_t 	= pws_cnt_h + pws_cnt_m + pws_cnt_l;

		lvt 		= atomic64_read(&dd->lvt);
		lvt_last 	= atomic64_xchg(&dd->lvt_last, lvt);

		if (unlikely(!pws_cnt_t))
			continue;

		/* for increasing vt */
		/* get largest VT gap btw flow */
		if (max_vt < lvt) {
			max_vt = lvt;
			max_per_vt = lvt - lvt_last;
		}
		if (min_vt > lvt && dd->active) {
			min_vt = lvt;
			min_id = dd->pid;
			min_per_vt = lvt - lvt_last;
		}

		/* for decreasing vt */
		/* calculate slowdown */
		slwdwn  = ((pws_cnt_h * h_wght) / h_wght)
			+ ((pws_cnt_m * h_wght) / m_wght)
			+ ((pws_cnt_l * h_wght) / l_wght)
			+ pws_cnt_t - 1;
		slwdwn /= pws_cnt_t;
		if (max_slwdwn < slwdwn) {
			max_slwdwn = slwdwn;
			/* check whether slowest queue use low class more than 50% */
			max_usage_chk = (2*pws_cnt_l) / pws_cnt_t;
		}
	}

	/* NO need to change scheme w/ only one flow exist */
	if (atomic_read(&dgd->nr_active_flows) < 2) {
		return;
	}

	/* weight change check */
	if (sysctl_d2fq_dw_en && next_cap_weight == 0)
	{
		/* decrease weight */
		if ( (max_slwdwn < sysctl_d2fq_cls_base)
			&& (sysctl_d2fq_cls_base > 3) )
		{
			next_cap_weight = max_slwdwn;
			if (next_cap_weight < D2FQ_CLS_WGHT_MIN)
				next_cap_weight = D2FQ_CLS_WGHT_MIN;
		}
		/* increase weight */
		else if (max_vt > min_vt + FAIR_THRSH
		    && max_usage_chk && sysctl_d2fq_cls_base < D2FQ_CLS_WGHT_MAX)
		{
			if (max_per_vt > min_per_vt) {
				next_cap_weight
				= ((max_per_vt * sysctl_d2fq_cls_base) + min_per_vt - 1)
					/ min_per_vt;
			}
			if (next_cap_weight > D2FQ_CLS_WGHT_MAX)
				next_cap_weight = D2FQ_CLS_WGHT_MAX;
		}

		if (next_cap_weight == sysctl_d2fq_cls_base) {
			next_cap_weight = 0;
		}
		/* need to send work to nvme device */
		if (next_cap_weight != 0) {
			INIT_WORK(&dgd->set_work, d2fq_call_set_weight);
			queue_work(dgd->d2fq_workqueue, &dgd->set_work);
		}
	}

	return;
}

static void d2fq_di_timer_fn(struct timer_list *t)
{
	struct d2fq_data *dd = from_timer(dd, t, di_timer);
	struct d2fq_global_data *dgd = dd->dgd;

	if (atomic_read(&dd->ir_cnt) > 0)
		return;

	dd->active = false;

	gh_release_min(&dgd->gh, dd->pid);
	if (atomic_dec_return(&dgd->nr_active_flows) < 1)
		mod_timer(&dgd->rs_timer, jiffies + D2FQ_RS_SLICE);

	if (unlikely(dd->exit_flag)) {
		atomic_dec(&dgd->nr_flows);
		kfree(dd);
	}

	return;
}

static void d2fq_rs_timer_fn(struct timer_list *t)
{
	struct d2fq_global_data *dgd = from_timer(dgd, t, rs_timer);

	drain_workqueue(dgd->d2fq_workqueue);
        next_cap_weight = 0;
	gh_reset_min(&dgd->gh);
	return;
}

unsigned d2fq_ioprio_to_weight(void)
{
	struct io_context *ioc = current->io_context;
	unsigned ioprio;
	unsigned weight;

	if (!ioc) {
		printk(KERN_ERR "d2fq: Fail to get io_context, using default weight=1\n");
		return 1;  /* 修正：返回 1 而不是 0，避免除以 0 */
	}

	ioprio = (unsigned)(ioc->ioprio);
	ioprio &= 0x000F;

	/* ioprio 范围是 0-7，weight = 8-ioprio = 1-8 */
	if (ioprio >= 8) {
		printk(KERN_WARNING "d2fq: Invalid ioprio=%u, clamping to 7\n", ioprio);
		ioprio = 7;
	}
	weight = 8 - ioprio;

	/* 安全检查：确保 weight 至少为 1 */
	if (weight == 0)
		weight = 1;

	return weight;
}

void d2fq_exit_dgd(struct request_queue *q)
{
	struct d2fq_global_data *dgd = q->dgd;

	del_timer_sync(&dgd->timer);
	del_timer_sync(&dgd->rs_timer);
	dgd->q = NULL;

	return;
}

void d2fq_init_dgd(struct request_queue *q)
{
	struct d2fq_global_data *dgd
		= kmalloc(sizeof(struct d2fq_global_data), GFP_KERNEL);
	dgd->q = q;
	q->dgd = dgd;

	INIT_LIST_HEAD(&dgd->dd_list);
	timer_setup(&dgd->timer, d2fq_timer_fn, 0);
	timer_setup(&dgd->rs_timer, d2fq_rs_timer_fn, 0);
	gh_reset_min (&dgd->gh);

	atomic_set(&dgd->nr_flows, 0);
	atomic_set(&dgd->nr_active_flows, 0);

	dgd->d2fq_workqueue = alloc_workqueue("kd2fqd",
		WQ_HIGHPRI, WQ_MAX_ACTIVE);
	if (!dgd->d2fq_workqueue)
		panic("Failed to create kd2fqd");

	INIT_WORK(&dgd->set_work, d2fq_call_set_weight);

	/* Debug: 輸出 D2FQ 參數和 threshold 計算示例 */
	{
		char m5_msg[400];
		/* 計算各 weight 的 threshold（單位：virtual units） */
		u64 thrsh_w8 = ((u64)sysctl_d2fq_thrsh * 8 / 8) * (840 / 8);  /* weight=8 */
		u64 thrsh_w4 = ((u64)sysctl_d2fq_thrsh * 4 / 8) * (840 / 4);  /* weight=4 */
		u64 thrsh_w1 = ((u64)sysctl_d2fq_thrsh * 1 / 8) * (840 / 1);  /* weight=1 */
		u64 md_range = thrsh_w8 * (100 - sysctl_d2fq_md_ratio) / 100;

		snprintf(m5_msg, sizeof(m5_msg),
			"D2FQ_INIT: thrsh_KB=%u md_ratio=%d force_prio=%d "
			"thrsh_vu[w8]=%llu thrsh_vu[w4]=%llu thrsh_vu[w1]=%llu md_range=%llu "
			"(reach_thrsh: w8=8MB w4=4MB w1=1MB)",
			sysctl_d2fq_thrsh, sysctl_d2fq_md_ratio, sysctl_d2fq_force_prio,
			(unsigned long long)thrsh_w8,
			(unsigned long long)thrsh_w4,
			(unsigned long long)thrsh_w1,
			(unsigned long long)md_range);
		m5_print(m5_msg, strlen(m5_msg));
	}

	return;
}
EXPORT_SYMBOL(d2fq_init_dgd);

struct d2fq_data* d2fq_assign_dd(void *dgd)
{
	struct d2fq_data *dd;
	unsigned long flags;
	u64 gvt;

	/* alloc nd to task struct */
	if (unlikely(!current->d2fq)) {
		spin_lock_irqsave(&current->group_leader->d2fq_lock, flags);
		if (!current->group_leader->d2fq)
			goto new_dd;
		else
			current->d2fq = current->group_leader->d2fq;
		spin_unlock_irqrestore(&current->group_leader->d2fq_lock, flags);
	}

	dd = (struct d2fq_data*)(current->d2fq);
	if (unlikely(dd->active == false))
	{
		int nr_active;
		dd->active = true;
		nr_active = atomic_inc_return(&dd->dgd->nr_active_flows);

		gvt = gh_return_min(&dd->dgd->gh);
		atomic64_set(&dd->lvt, gvt);
		atomic64_set(&dd->lvt_last, gvt);

		/* Debug: flow 重新激活 */
		{
			char m5_msg[200];
			snprintf(m5_msg, sizeof(m5_msg),
				"D2FQ_FLOW: REACTIVATE pid=%d weight=%u vt_unit=%u lvt=0x%llx gvt=0x%llx nr_active=%d",
				dd->pid, dd->weight, dd->vt_unit,
				(unsigned long long)gvt, (unsigned long long)gvt, nr_active);
			m5_print(m5_msg, strlen(m5_msg));
		}
	}

	return dd;

new_dd:
	dd = kmalloc(sizeof(struct d2fq_data), GFP_KERNEL);
	if (!dd) {
		printk(KERN_ERR "d2fq: Failed to allocate d2fq_data\n");
		spin_unlock_irqrestore(&current->group_leader->d2fq_lock, flags);
		return NULL;
	}

#ifdef GRP_L
	current->group_leader->d2fq = (void*)dd;
#endif
	current->d2fq = (void*)dd;

	dd->dgd = dgd;
	dd->weight = d2fq_ioprio_to_weight();

	/* 安全检查：確保 weight 不為 0（避免除以 0）*/
	if (dd->weight == 0) {
		printk(KERN_ERR "d2fq: weight is 0, forcing to 1\n");
		dd->weight = 1;
	}
	dd->vt_unit = 840 / dd->weight;

	/* 修正：只讀取一次 gvt，確保 lvt 和 lvt_last 一致 */
	gvt = gh_return_min(&((struct d2fq_global_data*)dgd)->gh);
	atomic64_set(&dd->lvt, gvt);
	atomic64_set(&dd->lvt_last, gvt);

#ifdef CONFIG_IOSCHED_D2FQ_VERBOSE
	atomic_set(&dd->cnt_h, 0);
	atomic_set(&dd->cnt_m, 0);
	atomic_set(&dd->cnt_l, 0);
#endif
	atomic_set(&dd->pws_cnt_h, 0);
	atomic_set(&dd->pws_cnt_m, 0);
	atomic_set(&dd->pws_cnt_l, 0);

	INIT_LIST_HEAD(&dd->ddlist);
	list_add(&dd->ddlist, &dd->dgd->dd_list);

	dd->active 	= true;
	atomic_inc(&dd->dgd->nr_active_flows);
	timer_setup(&dd->di_timer, d2fq_di_timer_fn, 0);
#ifdef GRP_L
	dd->pid		= current->group_leader->pid;
#else
	dd->pid		= current->pid;
#endif

	atomic_set(&dd->ir_cnt, 0);
	dd->exit_flag	= 0;

	atomic_inc(&dd->dgd->nr_flows);

	/* Debug: 新 flow 創建 */
	{
		char m5_msg[256];
		int nr_active = atomic_read(&dd->dgd->nr_active_flows);
		int nr_flows = atomic_read(&dd->dgd->nr_flows);
		snprintf(m5_msg, sizeof(m5_msg),
			"D2FQ_FLOW: NEW pid=%d weight=%u vt_unit=%u lvt=0x%llx gvt=0x%llx nr_active=%d nr_flows=%d",
			dd->pid, dd->weight, dd->vt_unit,
			(unsigned long long)gvt, (unsigned long long)gvt,
			nr_active, nr_flows);
		m5_print(m5_msg, strlen(m5_msg));
	}

#ifdef CONFIG_IOSCHED_D2FQ_VERBOSE
	printk(KERN_INFO "d2fq: (%5d)%s assign_dd: unit %u | weight %u | lvt %llx",
	dd->pid, current->comm, dd->vt_unit, dd->weight, atomic64_read(&dd->lvt));
#endif
	spin_unlock_irqrestore(&current->group_leader->d2fq_lock, flags);

	return dd;
}
EXPORT_SYMBOL(d2fq_assign_dd);

/* update minimum virtual time among flows */
void d2fq_update_gvt(struct d2fq_data *dd)
{
	struct d2fq_global_data *dgd = dd->dgd;
	int cur_pid = dd->pid;
	u64 lvt = atomic64_read(&dd->lvt);
	u64 gvt_before = gh_return_min(&dgd->gh);
	int holder_before = gh_holder_min(&dgd->gh);

	/* struct, holder, value */
	gh_update_min(&dgd->gh, cur_pid, lvt);

	{
		static u32 gvt_dbg_seq;
		u64 gvt_after = gh_return_min(&dgd->gh);
		int holder_after = gh_holder_min(&dgd->gh);

		/* 當 gvt 變化或 holder 變化時，輸出 debug 信息 */
		if (gvt_after != gvt_before || holder_after != holder_before) {
			if ((gvt_dbg_seq++ & 0x1FF) == 0) {  /* 每 512 次輸出一次 */
				char m5_msg[256];
				snprintf(m5_msg, sizeof(m5_msg),
					"D2FQ_GVT: pid=%d lvt=0x%llx gvt_before=0x%llx gvt_after=0x%llx holder_before=%d holder_after=%d",
					cur_pid, (unsigned long long)lvt,
					(unsigned long long)gvt_before,
					(unsigned long long)gvt_after,
					holder_before, holder_after);
				m5_print(m5_msg, strlen(m5_msg));
			}
		}
	}
	return;
}

/* backward vt progression */
void __d2fq_update_vt(struct d2fq_data *dd, unsigned cls, unsigned dlen)
{
	u64 tmp, lvt;
	u64 lvt_prev = atomic64_read(&dd->lvt);
	const char *cls_str = "UNK";

	/* 計算 lvt 增量：vt_unit * (dlen / 1024) */
	tmp = (u64)((dd->vt_unit * dlen) >> 10);

	/* 驗證：tmp 不應該為 0（除非 dlen < 1024） */
	if (tmp == 0 && dlen >= 1024) {
		char m5_msg[128];
		snprintf(m5_msg, sizeof(m5_msg),
			"D2FQ_WARN: lvt_delta=0 but dlen=%u vt_unit=%u",
			dlen, dd->vt_unit);
		m5_print(m5_msg, strlen(m5_msg));
	}

	switch (cls) {
#ifdef CONFIG_IOSCHED_D2FQ_VERBOSE
	case D2FQ_CLS_LOW:	atomic_add(tmp, &dd->pws_cnt_l); atomic_inc(&dd->cnt_l); break;
	case D2FQ_CLS_MEDIUM:	atomic_add(tmp, &dd->pws_cnt_m); atomic_inc(&dd->cnt_m); break;
	case D2FQ_CLS_HIGH:	atomic_add(tmp, &dd->pws_cnt_h); atomic_inc(&dd->cnt_h); break;
#else
	case D2FQ_CLS_LOW:	atomic_add(tmp, &dd->pws_cnt_l); break;
	case D2FQ_CLS_MEDIUM:	atomic_add(tmp, &dd->pws_cnt_m); break;
	case D2FQ_CLS_HIGH:	atomic_add(tmp, &dd->pws_cnt_h); break;
#endif
	default: break;
	}

	switch (cls) {
	case D2FQ_CLS_LOW: cls_str = "LOW"; break;
	case D2FQ_CLS_MEDIUM: cls_str = "MEDIUM"; break;
	case D2FQ_CLS_HIGH: cls_str = "HIGH"; break;
	default: break;
	}

	lvt = atomic64_add_return(tmp, &dd->lvt);
	if(unlikely(lvt >= U64_MAX-U8_MAX))
		printk(KERN_ERR "d2fq: overflow occurs on virtual time domain");
	{
		static u32 lvt_dbg_seq;
		if ((lvt_dbg_seq++ & 0x3FF) == 0) {
			char m5_msg[200];
			snprintf(m5_msg, sizeof(m5_msg),
				"D2FQ_DEBUG: lvt_update pid=%d cls=%s dlen=%u delta=%llu lvt_prev=0x%llx lvt_new=0x%llx",
				dd->pid, cls_str, dlen,
				(unsigned long long)tmp,
				(unsigned long long)lvt_prev,
				(unsigned long long)lvt);
			m5_print(m5_msg, strlen(m5_msg));
		}
	}
	/* Update global VT */
	d2fq_update_gvt(dd);
	/* no more inflight request */
	if(unlikely(atomic_dec_return(&dd->ir_cnt) < 1))
		timer_reduce(&dd->di_timer,
			jiffies + D2FQ_DI_SLICE*sysctl_d2fq_di_period);

	/* timer for dynamic weight adjustment */
	if (sysctl_d2fq_dw_en == 1)
		timer_reduce(&dd->dgd->timer,
			jiffies + D2FQ_PW_SLICE*sysctl_d2fq_dw_period);

	return;
}
EXPORT_SYMBOL(__d2fq_update_vt);

void exit_d2fq(struct task_struct *task)
{
	struct d2fq_data *dd = task->d2fq;
	u64 gvt;

	if (task == task->group_leader) {
#ifdef CONFIG_IOSCHED_D2FQ_VERBOSE
		gvt = gh_return_min(&dd->dgd->gh);

		printk(KERN_INFO
		"d2fq: (%5d) exit_d2fq: h=%9u | m=%9u | l=%9u || lvt=0x%9llx | gvt=0x%9llx |",
		current->pid,
		atomic_read(&dd->cnt_h), atomic_read(&dd->cnt_m), atomic_read(&dd->cnt_l),
		atomic64_read(&dd->lvt), gvt);

		list_del_init(&dd->ddlist);
#endif
		dd->exit_flag = 1;
		timer_reduce(&dd->di_timer,
			jiffies + D2FQ_DI_SLICE*sysctl_d2fq_di_period);
	}
}
EXPORT_SYMBOL(exit_d2fq);

int __d2fq_start_request(struct d2fq_data *dd)
{
	struct d2fq_global_data *dgd;
	u64 gvt, lvt, gap;
	u64 thrsh_local;
	u64 md_range;
	s64 gap_signed;
	bool gap_clamped = false;
	int prio_class;
	const char *reason;

	/* get global virtual time */
	dgd = (struct d2fq_global_data*)dd->dgd;
	gvt = gh_return_min(&dd->dgd->gh);
	lvt = atomic64_read(&dd->lvt);
	gap_signed = (s64)lvt - (s64)gvt;
	/* If flow is behind gvt, treat gap as 0 (should not be throttled). */
	if (gap_signed < 0) {
		gap = 0;
		gap_clamped = true;
	} else
		gap = (u64)gap_signed;

	/* inflight request counter */
	atomic_inc(&dd->ir_cnt);
	/*
	 * Per-weight threshold calculation:
	 * - sysctl_d2fq_thrsh = 8192 means 8MB for weight=8 flow
	 * - Lower weight flows get proportionally smaller thresholds
	 * - IMPORTANT: multiply by vt_unit to convert KB to virtual units
	 *   so that threshold and gap have the same unit
	 */
	{
		u32 w = dd->weight ? dd->weight : 1;
		u64 thrsh_in_KB = (u64)sysctl_d2fq_thrsh * w / 8;
		if (thrsh_in_KB == 0)
			thrsh_in_KB = 1;
		/* Convert to virtual units (same unit as gap) */
		thrsh_local = thrsh_in_KB * dd->vt_unit;
	}
	if (sysctl_d2fq_md_ratio <= 0 || sysctl_d2fq_md_ratio >= 100)
		md_range = thrsh_local / 2;
	else
		md_range = (thrsh_local * (100 - sysctl_d2fq_md_ratio)) / 100;

	if (sysctl_d2fq_force_prio >= D2FQ_CLS_HIGH &&
	    sysctl_d2fq_force_prio <= D2FQ_CLS_LOW) {
		prio_class = sysctl_d2fq_force_prio;
		reason = "force_prio";
		goto out_debug;
	}

	/* Fixed priority mapping: route by weight only (no dynamic gap logic). */
	if (dd->weight >= 8)
		prio_class = D2FQ_CLS_HIGH;
	else if (dd->weight >= 4)
		prio_class = D2FQ_CLS_MEDIUM;
	else
		prio_class = D2FQ_CLS_LOW;
	reason = "fixed_by_weight";

	/* 詳細 debug 印出 - 用 m5_print 輸出到 gem5 debug.txt */
out_debug:
	{
		static u32 dispatch_dbg_seq;
		static u32 dispatch_cnt_h, dispatch_cnt_m, dispatch_cnt_l;
		int holder_pid = gh_holder_min(&dgd->gh);

		/* 統計各 queue 的 dispatch 次數 */
		switch (prio_class) {
		case D2FQ_CLS_HIGH: dispatch_cnt_h++; break;
		case D2FQ_CLS_MEDIUM: dispatch_cnt_m++; break;
		case D2FQ_CLS_LOW: dispatch_cnt_l++; break;
		}

		/* 每 256 次輸出一次詳細 debug，或者當有特殊情況時 */
		if ((dispatch_dbg_seq++ & 0xFF) == 0 || gap_clamped) {
			char m5_msg[400];
			snprintf(m5_msg, sizeof(m5_msg),
				"D2FQ_DISPATCH: pid=%d w=%u vt_unit=%u gap=%llu gap_s=%lld clamp=%u "
				"lvt=0x%llx gvt=0x%llx holder=%d thrsh=%llu md=%llu "
				"prio=%s reason=%s [H:%u M:%u L:%u]",
				dd->pid, dd->weight, dd->vt_unit,
				(unsigned long long)gap, (long long)gap_signed, gap_clamped ? 1 : 0,
				(unsigned long long)lvt, (unsigned long long)gvt, holder_pid,
				(unsigned long long)thrsh_local, (unsigned long long)md_range,
				(prio_class == D2FQ_CLS_HIGH) ? "HIGH" :
				(prio_class == D2FQ_CLS_MEDIUM) ? "MEDIUM" : "LOW",
				reason,
				dispatch_cnt_h, dispatch_cnt_m, dispatch_cnt_l);
			m5_print(m5_msg, strlen(m5_msg));
		}
	}

	return prio_class;
}
EXPORT_SYMBOL(__d2fq_start_request);
#endif
