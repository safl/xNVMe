// SPDX-FileCopyrightText: Samsung Electronics Co., Ltd
//
// SPDX-License-Identifier: BSD-3-Clause

/**
 * HOMI's requests of the NVMe domain, served in-process over host memory
 * ======================================================================
 *
 * The server of xnvme_be_upcie_ipc_serve_local_start() serves two controllers that threads play:
 * their BAR0 is host memory, their admin queues are in the heap, a memfd, and so is their
 * configuration space; each thread completes each admin command it finds behind the tail doorbell,
 * successfully, unless the case mutes it or Bus Master Enable is clear. A
 * client connects with xnvme_be_upcie_ipc_serve_connect_local(), so each request runs HOMI's
 * handlers on the caller's thread, and sends the requests of the NVMe domain:
 *
 * - CTRLR gives the controller's base as opened;
 * - ADMIN_CMD submits Get Features and returns its completion, and returns -EPERM for the commands
 *   that create or delete I/O queues, Doorbell Buffer Config and Asynchronous Event Request;
 * - QPAIR_ALLOC creates a queue pair with a Create I/O CQ and a Create I/O SQ, QPAIR_FREE deletes
 * it with a Delete I/O SQ and a Delete I/O CQ, and a second QPAIR_FREE of it returns -ENOENT;
 * - a queue pair the client still holds when it disconnects is deleted on the client's behalf, on
 *   each controller it holds one on;
 * - DMA_MAP of a dma-buf returns -EINVAL for an offset into it, and an error for a pipe;
 * - the server enables the SMART / Health critical warnings and keeps an Asynchronous Event
 *   Request in flight, which the thread holds until the case completes it; the server then reads
 *   the log page the event names, submits the request again, and sends the client
 *   NVME_IPC_OP_ASYNC_EVENT, both when the event completes during a request of the client and
 *   when it completes while the admin queue is idle;
 * - the client of xnvme_be_upcie_ipc_client_init_connection() queues the event for
 *   xnvme_be_upcie_ipc_client_event_get(), and the descriptor of
 *   xnvme_be_upcie_ipc_client_event_fd() polls readable while it waits;
 * - DETACH returns -EBUSY while the client holds a queue pair on the controller;
 * - a CSTS with CFS set, or reading all ones, fails the controller;
 * - an admin command, a queue pair create or a queue pair delete that the controller does not
 *   complete within the admin timeout returns -ETIMEDOUT and fails the controller;
 * - a QPAIR_ALLOC that finds the heap full returns -ENOMEM and keeps nothing;
 * - DEVICE_RESET sets Bus Master Enable again and gives back the queue pairs of a client that
 *   went while their delete did not complete;
 * - the release of a client whose QPAIR_FREE timed out clears Bus Master Enable;
 * - a client's connect to a socket whose listener never accepts returns EAGAIN;
 * - a controller the kernel asks back gives back the queue pairs its clients held, and removing
 *   it from the server afterwards succeeds.
 *
 * No device is needed.
 */
#include <xnvme_be_upcie.h>
#include <xnvme_be_upcie_ipc_client.h>
#include <xnvme_be_upcie_ipc_serve.h>
#include <inttypes.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>

#define HEAP_NBYTES (32UL << 20) ///< A queue pair's PRP pool alone takes 4 MiB
#define BAR0_NBYTES 0x2000
#define AQ_DEPTH 32
#define MQES 63
#define ADMIN_TIMEOUT_MS 200
#define URI "0000:00:00.0"
#define URI2 "0000:00:01.0"

/** A controller a thread plays */
static struct fake {
	struct nvme_controller ctrl;
	uint8_t *bar0;
	pthread_t thread;
	volatile int stop;
	volatile int mute;       ///< Leave the commands without a completion
	uint8_t opcs[1024];      ///< The opcodes completed, in order
	volatile uint32_t nopcs; ///< How many of 'opcs' are set
	uint16_t head;           ///< The next submission queue entry to take
	uint16_t cq_tail;
	uint8_t phase;
	uint32_t aec;          ///< Command Dword 11 of the last Set Features
	volatile int aer_held; ///< Whether an Asynchronous Event Request waits for an event
	uint16_t aer_cid;      ///< Its cid
	volatile int aer_post; ///< Set to complete it with aer_cdw0; cleared once completed
	uint32_t aer_cdw0;
	struct nvme_command *sq; ///< The admin queue, in the heap; a close zeroes ctrl
	struct nvme_completion *cq;
	int cfg;        ///< Configuration space, a memfd; ctrl's config_fd is a dup of it
	int watch;      ///< Look at watch_sock at a shutdown, and end once disabled
	int watch_sock; ///< A client's socket, which the notice of a removal reaches
	volatile int notice_at_shutdown; ///< Whether watch_sock had a message at CC.SHN; -1 unseen
} g_fake, g_fake2;

#define CFG_COMMAND 4       ///< The offset of the Command register in configuration space
#define CFG_COMMAND_BME 0x4 ///< Bus Master Enable

static uint16_t
cfg_command(const struct fake *f)
{
	uint16_t cmd = 0;

	assert(pread(f->cfg, &cmd, sizeof(cmd), CFG_COMMAND) == sizeof(cmd));
	return cmd;
}

static void
cfg_command_set(const struct fake *f, uint16_t cmd)
{
	assert(pwrite(f->cfg, &cmd, sizeof(cmd), CFG_COMMAND) == sizeof(cmd));
}

static uint64_t
heap_used(void)
{
	uint64_t used;

	pthread_mutex_lock(&g_upcie_rte.mem.lock);
	used = dmamem_heap_used(&g_upcie_rte.mem.heap);
	pthread_mutex_unlock(&g_upcie_rte.mem.lock);

	return used;
}

#define LOG_FILL 0xA5 ///< The byte a Get Log Page fills the page with

/** Complete the command of `cid` with `cdw0`, as the controller posts a completion */
static void
fake_post(struct fake *f, uint16_t cid, uint32_t cdw0)
{
	volatile struct nvme_completion *cpl = &f->cq[f->cq_tail];

	cpl->cdw0 = cdw0;
	cpl->sqhd = f->head;
	cpl->sqid = 0;
	cpl->cid = cid;
	__atomic_store_n(&cpl->status, f->phase, __ATOMIC_RELEASE);
	f->cq_tail = (f->cq_tail + 1) % AQ_DEPTH;
	if (!f->cq_tail) {
		f->phase ^= 1;
	}
}

/** Write the log page a Get Log Page asks for, through its PRP1 into the heap */
static void
fake_log(const struct nvme_command *cmd)
{
	struct dmamem_heap *heap = &g_upcie_rte.mem.heap;
	size_t nbytes = (size_t)((cmd->cdw10 >> 16) + 1) * 4;

	memset(dmamem_heap_at_va(heap, cmd->prp1 - dmamem_heap_at_iova(heap, 0)), LOG_FILL,
	       nbytes);
}

/**
 * CC.EN shows in CSTS.RDY, and CC.SHN in CSTS.SHST as complete. A change of CC.EN resets the
 * controller, which then holds no command and takes the admin queue from its first entry.
 */
static void
fake_cc(struct fake *f)
{
	uint32_t cc = __atomic_load_n((uint32_t *)(f->bar0 + 0x14), __ATOMIC_ACQUIRE);
	uint32_t csts = __atomic_load_n((uint32_t *)(f->bar0 + 0x1C), __ATOMIC_ACQUIRE);
	uint32_t want = (csts & ~0xDU) | (cc & 0x1) | ((cc & (0x3 << 14)) ? (0x2 << 2) : 0);

	if ((cc & 0x1) != (csts & 0x1)) {
		f->head = 0;
		f->cq_tail = 0;
		f->phase = 1;
		f->aer_held = 0;
		__atomic_store_n((uint32_t *)(f->bar0 + NVME_REG_SQ0TDBL), 0, __ATOMIC_RELEASE);
	}
	if (want != csts) {
		__atomic_store_n((uint32_t *)(f->bar0 + 0x1C), want, __ATOMIC_RELEASE);
	}
}

static void *
fake_main(void *arg)
{
	struct fake *f = arg;
	struct nvme_command *sq = f->sq;

	while (!f->stop) {
		uint32_t tail;

		/* Before fake_cc() completes the shutdown, which the server waits for */
		if (f->watch && (f->notice_at_shutdown < 0) &&
		    (__atomic_load_n((uint32_t *)(f->bar0 + 0x14), __ATOMIC_ACQUIRE) &
		     (0x3 << 14))) {
			struct pollfd pfd = {.fd = f->watch_sock, .events = POLLIN};

			f->notice_at_shutdown = poll(&pfd, 1, 0) > 0;
		}
		fake_cc(f);
		/* Disabled, the controller is closed and its BAR0 unmapped next */
		if (f->watch &&
		    !(__atomic_load_n((uint32_t *)(f->bar0 + 0x1C), __ATOMIC_ACQUIRE) & 0x1)) {
			break;
		}
		/* Without Bus Master Enable the controller reads no command and writes no
		 * completion */
		if (!(cfg_command(f) & CFG_COMMAND_BME)) {
			usleep(100);
			continue;
		}
		tail = __atomic_load_n((uint32_t *)(f->bar0 + NVME_REG_SQ0TDBL), __ATOMIC_ACQUIRE);

		if (__atomic_load_n(&f->aer_post, __ATOMIC_ACQUIRE) && f->aer_held && !f->mute) {
			f->aer_held = 0;
			fake_post(f, f->aer_cid, f->aer_cdw0);
			__atomic_store_n(&f->aer_post, 0, __ATOMIC_RELEASE);
		}
		if ((tail == f->head) || f->mute) {
			usleep(100);
			continue;
		}
		while (f->head != tail) {
			struct nvme_command *cmd = &sq[f->head];

			f->head = (f->head + 1) % AQ_DEPTH;
			if (f->nopcs < sizeof(f->opcs)) {
				f->opcs[f->nopcs] = cmd->opc;
				__atomic_store_n(&f->nopcs, f->nopcs + 1, __ATOMIC_RELEASE);
			}
			switch (cmd->opc) {
			case 0x0C: ///< Asynchronous Event Request, completed by the case
				f->aer_held = 1;
				f->aer_cid = cmd->cid;
				continue;
			case 0x09: ///< Set Features
				f->aec = cmd->cdw11;
				break;
			case 0x02: ///< Get Log Page
				fake_log(cmd);
				break;
			}
			fake_post(f, cmd->cid, 0);
		}
	}

	return NULL;
}

/** The heap of a memfd, without an IOMMU, as the runtime of a serving process would have it */
static void
rte_up(void)
{
	assert(!dmamem_from_memfd(&g_upcie_rte.aspace.mem.dmem, NULL, HEAP_NBYTES, 4096));
	assert(!dmamem_heap_init(&g_upcie_rte.mem.heap, &g_upcie_rte.aspace.mem.dmem, 4096));
	g_upcie_rte.mode = XNVME_BE_UPCIE_MODE_VFIO_CDEV;
	g_upcie_rte.aspace.kind = UPCIE_IPC_ASPACE_KIND_NONE;
	g_upcie_rte.aspace_alive = 1;
	g_upcie_rte.mem.dmem = &g_upcie_rte.aspace.mem.dmem;
	g_upcie_rte.mem.dmem_alive = 1;
	g_upcie_rte.mem.heap_alive = 1;
}

static void
fake_up(struct fake *f, const char *uri)
{
	struct nvme_controller *ctrl = &f->ctrl;

	/* Mapped, as a removal unmaps it */
	f->bar0 = mmap(NULL, BAR0_NBYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1,
		       0);
	assert(f->bar0 != MAP_FAILED);
	ctrl->base.cap = (uint64_t)MQES | (1ULL << 24); // CAP.TO of 500 ms, CAP.DSTRD 0
	ctrl->base.cc = (6U << 16) | (4U << 20);        // CC.IOSQES 64 bytes, CC.IOCQES 16
	ctrl->base.admin_timeout_ms = ADMIN_TIMEOUT_MS;
	ctrl->base.nsqa = 4;
	ctrl->base.ncqa = 4;
	nvme_qid_bitmap_init(ctrl->qids);
	*(volatile uint64_t *)f->bar0 = ctrl->base.cap;

	f->cfg = memfd_create("config", 0);
	assert((f->cfg >= 0) && !ftruncate(f->cfg, 256));
	cfg_command_set(f, 0x0006); // Memory Space and Bus Master Enable

	ctrl->dev.backend = UPCIE_IPC_BACKEND_UIO;
	ctrl->dev.device_fd = -1;
	ctrl->dev.config_fd = dup(f->cfg);
	assert(ctrl->dev.config_fd >= 0);
	snprintf(ctrl->dev.func.bdf, sizeof(ctrl->dev.func.bdf), "%s", uri);
	ctrl->dev.func.bars[0].region = f->bar0;
	ctrl->dev.func.bars[0].size = BAR0_NBYTES;
	ctrl->dev.func.bars[0].fd = -1;

	/* In the heap, where nvme_controller_reset() and nvme_controller_close() find it */
	assert(!dmamem_heap_alloc(&g_upcie_rte.mem.heap, AQ_DEPTH * sizeof(struct nvme_command),
				  &ctrl->aq_sq_offset));
	assert(!dmamem_heap_alloc(&g_upcie_rte.mem.heap, AQ_DEPTH * sizeof(struct nvme_completion),
				  &ctrl->aq_cq_offset));
	f->sq = dmamem_heap_at_va(&g_upcie_rte.mem.heap, ctrl->aq_sq_offset);
	f->cq = dmamem_heap_at_va(&g_upcie_rte.mem.heap, ctrl->aq_cq_offset);
	memset(f->sq, 0, AQ_DEPTH * sizeof(struct nvme_command));
	memset(f->cq, 0, AQ_DEPTH * sizeof(struct nvme_completion));
	ctrl->aq.sq = f->sq;
	ctrl->aq.cq = f->cq;
	ctrl->aq.rpool = nvme_request_pool_alloc();
	assert(ctrl->aq.rpool);
	nvme_request_pool_init(ctrl->aq.rpool);
	ctrl->aq.sqdb = f->bar0 + NVME_REG_SQ0TDBL;
	ctrl->aq.cqdb = f->bar0 + NVME_REG_SQ0TDBL + 4;
	ctrl->aq.depth = AQ_DEPTH;
	ctrl->aq.tail_last_written = UINT16_MAX;
	ctrl->aq.phase = 1;
	ctrl->aq_alive = 1;
	f->phase = 1;

	assert(!pthread_create(&f->thread, NULL, fake_main, f));
}

/** Send `op` of the NVMe domain in `h`, of `nbytes`, about device `dev`, and take the reply */
static int
request_on(struct upcie_ipc_conn *conn, uint32_t dev, struct nvme_ipc_hdr *h, uint32_t op,
	   uint32_t nbytes)
{
	h->hdr.op = UPCIE_IPC_OP_DOMAIN;
	h->hdr.nbytes = nbytes;
	h->hdr.dev_index = dev;
	h->op = op;

	return upcie_ipc_conn_request(conn, &h->hdr, nbytes, NULL, 0, NULL, NULL);
}

static int
request(struct upcie_ipc_conn *conn, struct nvme_ipc_hdr *h, uint32_t op, uint32_t nbytes)
{
	return request_on(conn, 0, h, op, nbytes);
}

static int
admin(struct upcie_ipc_conn *conn, uint8_t opc, struct nvme_completion *cpl)
{
	struct nvme_ipc_admin_cmd a = {0};
	int err;

	a.cmd.opc = opc;
	a.cmd.cdw10 = 0x7; // Number of Queues, for Get Features
	err = request(conn, &a.hdr, NVME_IPC_OP_ADMIN_CMD, sizeof(a));
	if (cpl) {
		*cpl = a.cpl;
	}

	return err;
}

static int
qpair_alloc_on(struct upcie_ipc_conn *conn, uint32_t dev, uint32_t *qid)
{
	struct nvme_ipc_qpair_alloc q = {0};
	int err;

	q.depth = 8;
	err = request_on(conn, dev, &q.hdr, NVME_IPC_OP_QPAIR_ALLOC, sizeof(q));
	*qid = q.qpair.qid;

	return err;
}

static int
qpair_alloc(struct upcie_ipc_conn *conn, uint32_t *qid)
{
	return qpair_alloc_on(conn, 0, qid);
}

static int
qpair_free_on(struct upcie_ipc_conn *conn, uint32_t dev, uint32_t qid)
{
	struct nvme_ipc_qpair_free f = {.qid = qid};

	return request_on(conn, dev, &f.hdr, NVME_IPC_OP_QPAIR_FREE, sizeof(f));
}

static int
qpair_free(struct upcie_ipc_conn *conn, uint32_t qid)
{
	struct nvme_ipc_qpair_free q = {.qid = qid};

	return request(conn, &q.hdr, NVME_IPC_OP_QPAIR_FREE, sizeof(q));
}

static void
attach_to(struct upcie_ipc_conn *conn, uint32_t dev)
{
	struct upcie_ipc_attach attach = {0};
	int heap_fd = -1, aspace_fd = -1;

	assert(!upcie_ipc_conn_attach(conn, dev, &attach, &heap_fd, &aspace_fd));
	if (heap_fd >= 0) {
		close(heap_fd);
	}
	if (aspace_fd >= 0) {
		close(aspace_fd);
	}
}

static void
connect_attach(struct upcie_ipc_conn *conn)
{
	assert(!xnvme_be_upcie_ipc_serve_connect_local(conn));
	attach_to(conn, 0);
}

/** The events the client was sent */
static struct events {
	struct nvme_ipc_async_event ev[4];
	int n;
	int nreset;          ///< The NVME_IPC_OP_CTRLR_RESET notices
	uint32_t generation; ///< That of the last of them
	uint32_t device[4];  ///< The UPCIE_IPC_DEVICE_EVENT_* of the device events
	int ndevice;
} g_events;

static void
on_notice(void *XNVME_UNUSED(arg), const struct upcie_ipc_hdr *msg)
{
	const struct nvme_ipc_hdr *h = (const void *)msg;

	if ((msg->op == UPCIE_IPC_OP_DEVICE_EVENT) &&
	    (msg->nbytes >= sizeof(struct upcie_ipc_device_event))) {
		if (g_events.ndevice < 4) {
			g_events.device[g_events.ndevice] =
				((const struct upcie_ipc_device_event *)msg)->event;
		}
		g_events.ndevice += 1;
		return;
	}
	if ((msg->op == UPCIE_IPC_OP_DOMAIN) &&
	    (msg->nbytes >= sizeof(struct nvme_ipc_ctrlr_reset)) &&
	    (h->op == NVME_IPC_OP_CTRLR_RESET)) {
		g_events.nreset += 1;
		g_events.generation = ((const struct nvme_ipc_ctrlr_reset *)msg)->generation;
		return;
	}
	if ((msg->op != UPCIE_IPC_OP_DOMAIN) ||
	    (msg->nbytes < offsetof(struct nvme_ipc_async_event, log)) ||
	    (h->op != NVME_IPC_OP_ASYNC_EVENT)) {
		return;
	}
	if (g_events.n < 4) {
		memcpy(&g_events.ev[g_events.n], msg,
		       XNVME_MIN(msg->nbytes, sizeof(g_events.ev[0])));
	}
	g_events.n += 1;
}

/** Have the controller complete the Asynchronous Event Request it holds */
static void
fake_event(uint32_t cdw0)
{
	g_fake.aer_cdw0 = cdw0;
	__atomic_store_n(&g_fake.aer_post, 1, __ATOMIC_RELEASE);
	while (__atomic_load_n(&g_fake.aer_post, __ATOMIC_ACQUIRE)) {
		usleep(100);
	}
}

/**
 * Wait until the controller holds an Asynchronous Event Request again; nothing waits for its
 * completion, so the server's request may return before the thread takes it
 */
static int
fake_held(void)
{
	for (int i = 0; (i < 10000) && !g_fake.aer_held; ++i) {
		usleep(100);
	}

	return g_fake.aer_held;
}

/** Whether the one event sent is `cdw0`, with `nbytes` of the log page as the thread wrote it */
static int
event_is(uint32_t cdw0, uint32_t nbytes)
{
	const struct nvme_ipc_async_event *ev = &g_events.ev[0];

	const uint32_t msg_nbytes = offsetof(struct nvme_ipc_async_event, log) + nbytes;

	/* The notice carries the log read and no more, so a client of the base length takes
	 * every event but one with the Changed Namespace List */
	if ((g_events.n != 1) || (ev->hdr.hdr.dev_index != 0) || (ev->cdw0 != cdw0) ||
	    (ev->log_nbytes != nbytes) || (ev->hdr.hdr.nbytes != msg_nbytes)) {
		printf("  %d events; the first cdw0(0x%x) log_nbytes(%u) nbytes(%u), expected one "
		       "with cdw0(0x%x) log_nbytes(%u) nbytes(%u)\n",
		       g_events.n, ev->cdw0, ev->log_nbytes, ev->hdr.hdr.nbytes, cdw0, nbytes,
		       msg_nbytes);
		return 0;
	}
	for (uint32_t i = 0; i < nbytes; ++i) {
		if (ev->log[i] != LOG_FILL) {
			printf("  log[%u] is 0x%02x, expected 0x%02x\n", i, ev->log[i], LOG_FILL);
			return 0;
		}
	}

	return 1;
}

/** Whether the opcodes controller `f` completed since `from` are `want`, in order */
static int
opcs_of_since(const struct fake *f, uint32_t from, const uint8_t *want, uint32_t nwant)
{
	uint32_t n = __atomic_load_n(&f->nopcs, __ATOMIC_ACQUIRE) - from;

	if (n != nwant) {
		printf("  %u commands reached the controller, expected %u:", n, nwant);
		for (uint32_t i = 0; i < n; ++i) {
			printf(" 0x%02x", f->opcs[from + i]);
		}
		printf("\n");
		return 0;
	}
	for (uint32_t i = 0; i < nwant; ++i) {
		if (f->opcs[from + i] != want[i]) {
			printf("  command %u has opc(0x%02x), expected 0x%02x\n", i,
			       f->opcs[from + i], want[i]);
			return 0;
		}
	}

	return 1;
}

/** Whether the opcodes the first controller completed since `from` are `want`, in order */
static int
opcs_since(uint32_t from, const uint8_t *want, uint32_t nwant)
{
	return opcs_of_since(&g_fake, from, want, nwant);
}

static int
test_ctrlr(struct upcie_ipc_conn *conn)
{
	struct nvme_ipc_ctrlr c = {0};
	int err;

	err = request(conn, &c.hdr, NVME_IPC_OP_CTRLR, sizeof(c));
	if (err || (c.base.cap != g_fake.ctrl.base.cap) || (c.base.cc != g_fake.ctrl.base.cc)) {
		printf("FAILED: CTRLR err(%d) cap(0x%" PRIx64 ") cc(0x%x)\n", err, c.base.cap,
		       c.base.cc);
		return 1;
	}
	printf("PASSED: CTRLR gives the base the controller was opened with\n");

	return 0;
}

static int
test_admin(struct upcie_ipc_conn *conn)
{
	const uint8_t refused[] = {0x00, 0x01, 0x04, 0x05, 0x7C, 0x0C};
	const uint8_t get_features = 0x0A;
	struct nvme_completion cpl = {0};
	uint32_t from = g_fake.nopcs;
	int err;

	err = admin(conn, get_features, &cpl);
	if (err || !opcs_since(from, &get_features, 1) || (cpl.status & 0xFFFE)) {
		printf("FAILED: ADMIN_CMD Get Features err(%d) status(0x%x)\n", err, cpl.status);
		return 1;
	}
	from = g_fake.nopcs;
	for (size_t i = 0; i < sizeof(refused); ++i) {
		err = admin(conn, refused[i], NULL);
		if (err != -EPERM) {
			printf("FAILED: ADMIN_CMD opc(0x%02x) err(%d), expected -EPERM\n",
			       refused[i], err);
			return 1;
		}
	}
	if (!opcs_since(from, NULL, 0)) {
		printf("FAILED: a refused ADMIN_CMD reached the controller\n");
		return 1;
	}
	printf("PASSED: ADMIN_CMD submits Get Features and refuses the queue commands, "
	       "Doorbell Buffer Config and Asynchronous Event Request\n");

	return 0;
}

/* A client detaches from a controller only once it has handed back its queue pairs there */
static int
test_detach_holding(void)
{
	struct upcie_ipc_conn conn = {0};
	uint32_t qid = 0;
	int alloc, held, freed, detach;

	assert(!xnvme_be_upcie_ipc_serve_connect_local(&conn));
	attach_to(&conn, 1);
	alloc = qpair_alloc_on(&conn, 1, &qid);
	held = upcie_ipc_conn_detach(&conn, 1);
	freed = alloc ? alloc : qpair_free_on(&conn, 1, qid);
	detach = upcie_ipc_conn_detach(&conn, 1);
	xnvme_be_upcie_ipc_serve_disconnect_local(&conn);

	if (alloc || (held != -EBUSY) || freed || detach) {
		printf("FAILED: DETACH holding a queue pair err(%d), expected -EBUSY; alloc(%d) "
		       "free(%d) detach after(%d)\n",
		       held, alloc, freed, detach);
		return 1;
	}
	printf("PASSED: DETACH holding a queue pair returns -EBUSY, and succeeds after "
	       "QPAIR_FREE\n");

	return 0;
}

static int
test_qpair(struct upcie_ipc_conn *conn)
{
	const uint8_t create[] = {0x05, 0x01}, delete[] = {0x00, 0x04};
	uint32_t from = g_fake.nopcs, qid = 0;
	int err;

	err = qpair_alloc(conn, &qid);
	if (err || !qid || !opcs_since(from, create, 2)) {
		printf("FAILED: QPAIR_ALLOC err(%d) qid(%u)\n", err, qid);
		return 1;
	}
	from = g_fake.nopcs;
	err = qpair_free(conn, qid);
	if (err || !opcs_since(from, delete, 2)) {
		printf("FAILED: QPAIR_FREE of qid(%u) err(%d)\n", qid, err);
		return 1;
	}
	err = qpair_free(conn, qid);
	if (err != -ENOENT) {
		printf("FAILED: a second QPAIR_FREE of qid(%u) err(%d), expected -ENOENT\n", qid,
		       err);
		return 1;
	}
	printf("PASSED: QPAIR_ALLOC creates a queue pair and QPAIR_FREE deletes it, once\n");

	return 0;
}

static int
test_release(void)
{
	const uint8_t delete[] = {0x00, 0x04};
	struct upcie_ipc_conn conn = {0};
	uint32_t from, qid = 0;
	int err;

	connect_attach(&conn);
	err = qpair_alloc(&conn, &qid);
	if (err) {
		printf("FAILED: QPAIR_ALLOC err(%d)\n", err);
		return 1;
	}
	from = g_fake.nopcs;
	xnvme_be_upcie_ipc_serve_disconnect_local(&conn);
	if (!opcs_since(from, delete, 2)) {
		printf("FAILED: qid(%u) of a client that disconnected was not deleted\n", qid);
		return 1;
	}
	printf("PASSED: a queue pair held at disconnect is deleted on the client's behalf\n");

	return 0;
}

static int
test_release_two(void)
{
	const uint8_t delete[] = {0x00, 0x04};
	struct upcie_ipc_conn conn = {0};
	uint32_t from, from2, qid = 0, qid2 = 0;
	int err, err2;

	connect_attach(&conn);
	attach_to(&conn, 1);
	err = qpair_alloc_on(&conn, 0, &qid);
	err2 = qpair_alloc_on(&conn, 1, &qid2);
	if (err || err2) {
		printf("FAILED: QPAIR_ALLOC on two controllers; err(%d) err(%d)\n", err, err2);
		xnvme_be_upcie_ipc_serve_disconnect_local(&conn);
		return 1;
	}
	from = g_fake.nopcs;
	from2 = g_fake2.nopcs;
	xnvme_be_upcie_ipc_serve_disconnect_local(&conn);
	if (!opcs_of_since(&g_fake, from, delete, 2) ||
	    !opcs_of_since(&g_fake2, from2, delete, 2)) {
		printf("FAILED: the queue pairs qid(%u) and qid(%u) of a client on two "
		       "controllers "
		       "were not both deleted at disconnect\n",
		       qid, qid2);
		return 1;
	}
	printf("PASSED: queue pairs held on two controllers at disconnect are deleted on both\n");

	return 0;
}

static int
test_aer_start(void)
{
	/* Identify, Get Features, Set Features and the Asynchronous Event Request */
	const uint8_t start[] = {0x06, 0x0A, 0x09, 0x0C};

	if (!fake_held() || !opcs_since(0, start, sizeof(start)) ||
	    ((g_fake.aec & 0xFF) != 0xFF)) {
		printf("FAILED: at ctrlr_add, Set Features AEC(0x%x), request held(%d)\n",
		       g_fake.aec, g_fake.aer_held);
		return 1;
	}
	printf("PASSED: the server enables the critical warnings and submits an Asynchronous "
	       "Event Request\n");

	return 0;
}

static int
test_aer_in_request(struct upcie_ipc_conn *conn)
{
	/* The client's Get Features, then the server's Get Log Page and Asynchronous Event Request
	 */
	const uint8_t want[] = {0x0A, 0x02, 0x0C};
	const uint32_t cdw0 = (0x02U << 16) | 0x01U; ///< SMART / Health status, its log page
	uint32_t from;
	int err;

	memset(&g_events, 0, sizeof(g_events));
	fake_event(cdw0);
	from = g_fake.nopcs;
	err = admin(conn, 0x0A, NULL);
	if (err || !fake_held() || !opcs_since(from, want, sizeof(want)) || !event_is(cdw0, 512)) {
		printf("FAILED: an event completing in a request; err(%d)\n", err);
		return 1;
	}
	printf("PASSED: an event that completes during a request is sent with its log page\n");

	return 0;
}

static int
test_aer_idle(struct upcie_ipc_conn *conn)
{
	const uint8_t want[] = {0x02, 0x0C};
	const uint8_t resubmit = 0x0C;
	const uint32_t changed = (0x04U << 16) | 0x02U; ///< Notice, Changed Namespace List
	const uint32_t other = (0x0DU << 16) | 0x02U;   ///< Notice, a page the client reads itself
	uint32_t from;
	int err;

	memset(&g_events, 0, sizeof(g_events));
	fake_event(changed);
	from = g_fake.nopcs;
	xnvme_be_upcie_ipc_serve_poll();
	err = upcie_ipc_conn_alive(conn);
	if (err || !fake_held() || !opcs_since(from, want, sizeof(want)) ||
	    !event_is(changed, 4096)) {
		printf("FAILED: an event completing while idle; err(%d)\n", err);
		return 1;
	}

	memset(&g_events, 0, sizeof(g_events));
	fake_event(other);
	from = g_fake.nopcs;
	xnvme_be_upcie_ipc_serve_poll();
	err = upcie_ipc_conn_alive(conn);
	if (err || !fake_held() || !opcs_since(from, &resubmit, 1) || !event_is(other, 0)) {
		printf("FAILED: an event of a log page the server does not read; err(%d)\n", err);
		return 1;
	}
	printf("PASSED: an event that completes while idle is sent at the next poll, and without "
	       "a log page the server does not read\n");

	return 0;
}

/** Whether `fd` polls readable */
static int
readable(int fd)
{
	struct pollfd pfd = {.fd = fd, .events = POLLIN};

	return poll(&pfd, 1, 0) == 1;
}

/** Whether `ev` is an ASYNC event of `cdw0` with `nbytes` of the log page the thread wrote */
static int
dev_event_is(const struct xnvme_dev_event *ev, uint32_t cdw0, uint32_t nbytes)
{
	if ((ev->kind != XNVME_DEV_EVENT_ASYNC) || (ev->cdw0 != cdw0) ||
	    (ev->log_nbytes != nbytes) || (nbytes && (ev->log[nbytes - 1] != LOG_FILL))) {
		printf("  kind(%u) cdw0(0x%x) log_nbytes(%u), expected ASYNC cdw0(0x%x) "
		       "log_nbytes(%u)\n",
		       ev->kind, ev->cdw0, ev->log_nbytes, cdw0, nbytes);
		return 0;
	}

	return 1;
}

/*
 * The client of libxnvme: a process serving itself takes events with event_get alone, and a
 * client of homi polls the descriptor of event_fd, which this process stands in for by clearing
 * self_served while it asks for one
 */
static int
test_client_events(void)
{
	const uint32_t smart = (0x02U << 16) | 0x01U;
	const uint32_t changed = (0x04U << 16) | 0x02U;
	struct xnvme_dev_event ev = {0};
	int err, fd, failed = 0;

	g_upcie_rte.self_served = 1;
	err = xnvme_be_upcie_ipc_client_init_connection(0, URI, NULL);
	if (err) {
		printf("FAILED: xnvme_be_upcie_ipc_client_init_connection(); err(%d)\n", err);
		g_upcie_rte.self_served = 0;
		return 1;
	}

	fd = xnvme_be_upcie_ipc_client_event_fd(0);
	err = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	if ((fd != -ENOTSUP) || (err != -EAGAIN)) {
		printf("FAILED: serving itself, event_fd(%d) and event_get(%d) before an event\n",
		       fd, err);
		failed = 1;
	}

	fake_event(smart);
	err = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	if (!failed && (err || !fake_held() || !dev_event_is(&ev, smart, 512))) {
		printf("FAILED: serving itself, event_get(%d) of an event\n", err);
		failed = 1;
	}

	g_upcie_rte.self_served = 0;
	fd = xnvme_be_upcie_ipc_client_event_fd(0);
	if (!failed && ((fd < 0) || readable(fd))) {
		printf("FAILED: event_fd(%d) without an event\n", fd);
		failed = 1;
	}
	fake_event(changed);
	xnvme_be_upcie_ipc_serve_poll();
	if (!failed && !readable(fd)) {
		printf("FAILED: event_fd(%d) does not poll readable with an event waiting\n", fd);
		failed = 1;
	}
	err = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	if (!failed && (err || !fake_held() || !dev_event_is(&ev, changed, 4096))) {
		printf("FAILED: event_get(%d) of an event the descriptor told of\n", err);
		failed = 1;
	}
	err = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	if (!failed && ((err != -EAGAIN) || readable(fd))) {
		printf("FAILED: once taken, event_get(%d), the descriptor readable(%d)\n", err,
		       readable(fd));
		failed = 1;
	}

	g_upcie_rte.self_served = 1;
	xnvme_be_upcie_ipc_client_disconnect();
	g_upcie_rte.self_served = 0;

	if (!failed) {
		printf("PASSED: the client queues each event for event_get, and event_fd polls "
		       "readable while one waits\n");
	}

	return failed;
}

/*
 * An open that fails after the attach, here at mapping BAR0, which the fake's device cannot
 * export, detaches again: the controller's event queue is gone with the attachment
 */
static int
test_client_attach_undone(void)
{
	struct xnvme_be_upcie_ctrlr ctrlr = {0};
	struct xnvme_dev_event ev;
	int err, got;

	g_upcie_rte.self_served = 1;
	err = xnvme_be_upcie_ipc_client_init_connection(0, URI, &ctrlr);
	got = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	xnvme_be_upcie_ipc_client_disconnect();
	g_upcie_rte.self_served = 0;

	if (!err || ctrlr.attached || (got != -ENOTCONN)) {
		printf("FAILED: an open failing after the attach; err(%d) attached(%d) "
		       "event_get(%d), expected -ENOTCONN\n",
		       err, ctrlr.attached, got);
		return 1;
	}
	printf("PASSED: an open failing after the attach detaches again; err(%d)\n", err);

	return 0;
}

/** Whether the client was sent the one device event `event` */
static int
device_event_is(uint32_t event)
{
	if ((g_events.ndevice != 1) || (g_events.device[0] != event)) {
		printf("  %d device events; the first %u, expected one of %u\n", g_events.ndevice,
		       g_events.device[0], event);
		return 0;
	}

	return 1;
}

/*
 * In a child process, since a failed controller stays failed: CSTS reads as `csts`, with CFS set
 * or all ones as from a controller no longer on the bus; the server marks the controller failed
 * when it polls, and the client is told
 */
static int
csts_fails(struct upcie_ipc_conn *conn, int all_ones)
{
	volatile uint32_t *csts = (volatile uint32_t *)(g_fake.bar0 + 0x1C);
	int status = 0;
	pid_t pid;

	pid = fork();
	assert(pid >= 0);
	if (!pid) {
		struct nvme_completion cpl = {0};
		int err;

		memset(&g_events, 0, sizeof(g_events));
		*csts = all_ones ? UINT32_MAX : (*csts | 0x2); // CSTS.CFS
		xnvme_be_upcie_ipc_serve_poll();
		upcie_ipc_conn_alive(conn);
		err = !device_event_is(UPCIE_IPC_DEVICE_EVENT_FAILED) || !admin(conn, 0x06, &cpl);
		fflush(stdout);
		_exit(err);
	}
	assert(waitpid(pid, &status, 0) == pid);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		printf("FAILED: a controller whose CSTS %s is failed, and its clients told\n",
		       all_ones ? "reads all ones" : "has CFS set");
		return 1;
	}
	printf("PASSED: a controller whose CSTS %s is failed, and its clients told\n",
	       all_ones ? "reads all ones" : "has CFS set");

	return 0;
}

static int
test_csts_fatal(struct upcie_ipc_conn *conn)
{
	return csts_fails(conn, 0) + csts_fails(conn, 1);
}

/*
 * In a child process, where no fake completes a command: a QPAIR_ALLOC whose create does not
 * complete keeps the qid, since a late create would still land in the queues, and fails the
 * controller, since a late completion would answer the next command
 */
static int
test_qpair_create_timeout(struct upcie_ipc_conn *conn)
{
	int status = 0;
	pid_t pid;

	pid = fork();
	assert(pid >= 0);
	if (!pid) {
		uint64_t before[NVME_QID_BITMAP_WORDS];
		uint32_t qid = 0;
		int err, kept;

		int detach;

		memcpy(before, g_fake.ctrl.qids, sizeof(before));
		memset(&g_events, 0, sizeof(g_events));
		err = qpair_alloc(conn, &qid);
		upcie_ipc_conn_alive(conn);
		kept = memcmp(before, g_fake.ctrl.qids, sizeof(before)) != 0;
		/* The client still holds the queue pair, which the controller may reach */
		detach = upcie_ipc_conn_detach(conn, 0);
		if ((err != -ETIMEDOUT) || !kept || (detach != -EBUSY)) {
			printf("  err(%d) qid kept(%d) detach(%d), expected -ETIMEDOUT, kept and "
			       "-EBUSY\n",
			       err, kept, detach);
		}
		fflush(stdout);
		_exit((err != -ETIMEDOUT) || !kept || (detach != -EBUSY) ||
		      !device_event_is(UPCIE_IPC_DEVICE_EVENT_FAILED));
	}
	assert(waitpid(pid, &status, 0) == pid);
	if (!WIFEXITED(status) || WEXITSTATUS(status)) {
		printf("FAILED: a queue pair create that does not complete keeps the qid and "
		       "fails "
		       "the controller\n");
		return 1;
	}
	printf("PASSED: a queue pair create that does not complete keeps the qid and fails the "
	       "controller\n");

	return 0;
}

/*
 * In a child process, where no fake completes a command: a QPAIR_FREE whose delete does not
 * complete returns -ETIMEDOUT, keeps the qid, since the controller may still use the queues, and
 * fails the controller; a second QPAIR_FREE of it returns -EIO
 */
static int
test_qpair_delete_timeout(struct upcie_ipc_conn *conn)
{
	uint32_t qid = 0;
	int status = 0, err;
	pid_t pid;

	err = qpair_alloc(conn, &qid);
	if (err) {
		printf("FAILED: QPAIR_ALLOC before the delete that times out; err(%d)\n", err);
		return 1;
	}

	pid = fork();
	assert(pid >= 0);
	if (!pid) {
		uint64_t before[NVME_QID_BITMAP_WORDS];
		int again, kept;

		int detach;

		memcpy(before, g_fake.ctrl.qids, sizeof(before));
		memset(&g_events, 0, sizeof(g_events));
		err = qpair_free(conn, qid);
		upcie_ipc_conn_alive(conn);
		again = qpair_free(conn, qid);
		kept = memcmp(before, g_fake.ctrl.qids, sizeof(before)) == 0;
		detach = upcie_ipc_conn_detach(conn, 0);
		if ((err != -ETIMEDOUT) || (again != -EIO) || !kept || (detach != -EBUSY)) {
			printf("  err(%d) again(%d) qid kept(%d) detach(%d), expected -ETIMEDOUT, "
			       "-EIO, kept and -EBUSY\n",
			       err, again, kept, detach);
		}
		fflush(stdout);
		_exit((err != -ETIMEDOUT) || (again != -EIO) || !kept || (detach != -EBUSY) ||
		      !device_event_is(UPCIE_IPC_DEVICE_EVENT_FAILED));
	}
	assert(waitpid(pid, &status, 0) == pid);

	err = qpair_free(conn, qid);
	if (!WIFEXITED(status) || WEXITSTATUS(status) || err) {
		printf("FAILED: a queue pair delete that does not complete keeps the qid and "
		       "fails "
		       "the controller; free in the parent err(%d)\n",
		       err);
		return 1;
	}
	printf("PASSED: a queue pair delete that does not complete keeps the qid and fails the "
	       "controller\n");

	return 0;
}

/*
 * DMA_MAP of a dma-buf at an IOVA the server chooses returns -EINVAL for an offset into the
 * dma-buf, and an error for a descriptor that is no dma-buf
 */
static int
test_dma_map_args(struct upcie_ipc_conn *conn)
{
	struct upcie_ipc_dma_map m = {0};
	int fds[2], at_offset, not_dmabuf;

	assert(!pipe(fds));
	m.hdr.dev_index = 0;
	m.flags = UPCIE_IPC_DMA_MAP_FLAG_READ | UPCIE_IPC_DMA_MAP_FLAG_WRITE |
		  UPCIE_IPC_DMA_MAP_FLAG_DMABUF | UPCIE_IPC_DMA_MAP_FLAG_ANY_IOVA;
	m.offset = 4096;
	m.size = 4096;
	m.page_size = 4096;
	at_offset = upcie_ipc_conn_dma_map(conn, &m, fds[0]);
	m.offset = 0;
	not_dmabuf = upcie_ipc_conn_dma_map(conn, &m, fds[0]);
	close(fds[0]);
	close(fds[1]);

	if ((at_offset != -EINVAL) || (not_dmabuf >= 0)) {
		printf("FAILED: DMA_MAP at an offset err(%d), expected -EINVAL; of a pipe "
		       "err(%d), "
		       "expected an error\n",
		       at_offset, not_dmabuf);
		return 1;
	}
	printf("PASSED: DMA_MAP of a dma-buf at an offset returns -EINVAL, and of a pipe "
	       "err(%d)\n",
	       not_dmabuf);

	return 0;
}

/*
 * A QPAIR_ALLOC that finds the heap full returns -ENOMEM and keeps nothing: once the heap has
 * room, the client allocates and frees a queue pair and detaches, and the controller stays up
 */
static int
test_qpair_alloc_enomem(void)
{
	struct upcie_ipc_conn conn = {0};
	uint64_t offsets[64];
	uint32_t qid = 0, again = 0;
	int n = 0, full, kept, alloc, freed, detach;

	connect_attach(&conn);
	conn.notice = on_notice;
	memset(&g_events, 0, sizeof(g_events));
	while ((n < 64) && !upcie_ipc_conn_heap_alloc(&conn, 1 << 20, 4096, &offsets[n], NULL)) {
		n++;
	}
	full = qpair_alloc(&conn, &qid);
	for (int i = 0; i < n; ++i) {
		assert(!upcie_ipc_conn_heap_free(&conn, offsets[i]));
	}
	/* DETACH refuses a client that holds a queue pair */
	kept = upcie_ipc_conn_detach(&conn, 0);
	attach_to(&conn, 0);
	alloc = qpair_alloc(&conn, &again);
	freed = alloc ? alloc : qpair_free(&conn, again);
	detach = upcie_ipc_conn_detach(&conn, 0);
	upcie_ipc_conn_alive(&conn);
	xnvme_be_upcie_ipc_serve_disconnect_local(&conn);

	if ((n == 64) || (full != -ENOMEM) || kept || alloc || freed || detach ||
	    g_events.ndevice || !(cfg_command(&g_fake) & CFG_COMMAND_BME)) {
		printf("FAILED: QPAIR_ALLOC with the heap full err(%d), expected -ENOMEM; after: "
		       "detach(%d) alloc(%d) free(%d) detach(%d) device events(%d) "
		       "command(0x%04x)\n",
		       full, kept, alloc, freed, detach, g_events.ndevice, cfg_command(&g_fake));
		return 1;
	}
	printf("PASSED: QPAIR_ALLOC with the heap full returns -ENOMEM and keeps nothing\n");

	return 0;
}

/*
 * DEVICE_RESET resets the controller and sets it up again: the client is sent
 * NVME_IPC_OP_CTRLR_RESET, the queue pair it held is lost and handed back with QPAIR_FREE without
 * a delete command, a new one is created, and the server holds an Asynchronous Event Request
 * again
 */
static int
test_reset(struct upcie_ipc_conn *conn)
{
	struct upcie_ipc_hdr reset = {
		.op = UPCIE_IPC_OP_DEVICE_RESET, .nbytes = sizeof(reset), .dev_index = 0};
	struct nvme_completion cpl = {0};
	uint32_t qid = 0, again = 0, before;
	uint64_t used = heap_used();
	int err, freed, alloced, deleted = 0, held;

	memset(&g_events, 0, sizeof(g_events));
	err = qpair_alloc(conn, &qid);
	if (err) {
		printf("FAILED: QPAIR_ALLOC before the reset; err(%d)\n", err);
		return 1;
	}

	err = upcie_ipc_conn_request(conn, &reset, sizeof(reset), NULL, 0, NULL, NULL);
	upcie_ipc_conn_alive(conn);
	g_fake.ctrl.base.admin_timeout_ms = ADMIN_TIMEOUT_MS;

	before = __atomic_load_n(&g_fake.nopcs, __ATOMIC_ACQUIRE);
	freed = qpair_free(conn, qid);
	for (uint32_t i = before; i < __atomic_load_n(&g_fake.nopcs, __ATOMIC_ACQUIRE); ++i) {
		deleted += (g_fake.opcs[i] == 0x00) || (g_fake.opcs[i] == 0x04);
	}
	alloced = qpair_alloc(conn, &again);
	if (!alloced) {
		qpair_free(conn, again);
	}
	held = fake_held();

	if (err || (g_events.nreset != 1) || (g_events.generation != 1) || freed || deleted ||
	    alloced || !held || admin(conn, 0x0A, &cpl) || (heap_used() != used)) {
		printf("FAILED: DEVICE_RESET; err(%d) notices(%d) generation(%u) free(%d) "
		       "deletes(%d) alloc(%d) aer held(%d) heap used before(%" PRIu64
		       ") after(%" PRIu64 ")\n",
		       err, g_events.nreset, g_events.generation, freed, deleted, alloced, held,
		       used, heap_used());
		return 1;
	}
	printf("PASSED: DEVICE_RESET sets the controller up again and the client hands back its "
	       "lost queue pair\n");

	return 0;
}

/*
 * A client goes while its queue pair's delete does not complete: the release fails, so the base
 * clears Bus Master Enable and the controller fails. DEVICE_RESET of another client sets Bus
 * Master Enable again, resets the controller, and gives back the queue pair's qid and memory,
 * which no client hands back.
 */
static int
test_release_timeout_reset(struct upcie_ipc_conn *conn)
{
	uint64_t qids[NVME_QID_BITMAP_WORDS];
	struct upcie_ipc_conn a = {0}, b = {0};
	uint64_t used = heap_used();
	uint32_t qid = 0, again = 0, lost;
	struct xnvme_dev_event ev = {0};
	int alloc, stopped, reset, realloc, freed, back, counted;

	/* A client of libxnvme, which counts the reset that takes its queues */
	g_upcie_rte.self_served = 1;
	assert(!xnvme_be_upcie_ipc_client_init_connection(0, URI, NULL));
	g_upcie_rte.self_served = 0;
	lost = xnvme_be_upcie_ipc_client_lost(0);

	memcpy(qids, g_fake.ctrl.qids, sizeof(qids));
	connect_attach(&a);
	alloc = qpair_alloc(&a, &qid);
	g_fake.mute = 1;
	xnvme_be_upcie_ipc_serve_disconnect_local(&a);
	stopped = !(cfg_command(&g_fake) & CFG_COMMAND_BME);
	g_fake.mute = 0;

	assert(!xnvme_be_upcie_ipc_serve_connect_local(&b));
	reset = upcie_ipc_conn_device_reset(&b, 0);
	g_fake.ctrl.base.admin_timeout_ms = ADMIN_TIMEOUT_MS;
	attach_to(&b, 0);
	realloc = qpair_alloc(&b, &again);
	freed = realloc ? realloc : qpair_free(&b, again);
	xnvme_be_upcie_ipc_serve_disconnect_local(&b);
	back = (heap_used() == used) && !memcmp(qids, g_fake.ctrl.qids, sizeof(qids));
	upcie_ipc_conn_alive(conn); ///< Takes the notices of the failure and the reset
	while (!xnvme_be_upcie_ipc_client_event_get(0, &ev)) {
	}
	counted = xnvme_be_upcie_ipc_client_lost(0) == lost + 1;
	g_upcie_rte.self_served = 1;
	xnvme_be_upcie_ipc_client_disconnect();
	g_upcie_rte.self_served = 0;

	if (alloc || !stopped || reset || realloc || freed || !back || !counted) {
		printf("FAILED: a release whose delete times out, then DEVICE_RESET; alloc(%d) "
		       "bus master cleared(%d) reset(%d) alloc after(%d) free(%d) heap used "
		       "before(%" PRIu64 ") after(%" PRIu64 ") reset counted(%d)\n",
		       alloc, stopped, reset, realloc, freed, used, heap_used(), counted);
		cfg_command_set(&g_fake, 0x0006);
		return 1;
	}
	printf("PASSED: DEVICE_RESET after a release whose delete timed out gives back the queue "
	       "pair\n");

	return 0;
}

/*
 * A client goes after a QPAIR_FREE that timed out: the queue pair is stuck, so the controller may
 * still reach the client's memory, and the release has the base clear Bus Master Enable before it
 * frees the memory. DEVICE_RESET of another client then gives back the queue pair.
 */
static int
test_release_after_stuck(struct upcie_ipc_conn *conn)
{
	struct upcie_ipc_conn a = {0}, b = {0};
	uint64_t used = heap_used();
	uint32_t qid = 0;
	int alloc, freed, stopped, reset;

	connect_attach(&a);
	alloc = qpair_alloc(&a, &qid);
	g_fake.mute = 1;
	freed = qpair_free(&a, qid);
	g_fake.mute = 0;
	xnvme_be_upcie_ipc_serve_disconnect_local(&a);
	stopped = !(cfg_command(&g_fake) & CFG_COMMAND_BME);

	assert(!xnvme_be_upcie_ipc_serve_connect_local(&b));
	reset = upcie_ipc_conn_device_reset(&b, 0);
	g_fake.ctrl.base.admin_timeout_ms = ADMIN_TIMEOUT_MS;
	xnvme_be_upcie_ipc_serve_disconnect_local(&b);
	upcie_ipc_conn_alive(conn); ///< Takes the notices of the failure and the reset

	if (alloc || (freed != -ETIMEDOUT) || !stopped || reset || (heap_used() != used)) {
		printf("FAILED: a release after a QPAIR_FREE that timed out; alloc(%d) free(%d) "
		       "bus master cleared(%d) reset(%d) heap used before(%" PRIu64
		       ") after(%" PRIu64 ")\n",
		       alloc, freed, stopped, reset, used, heap_used());
		cfg_command_set(&g_fake, 0x0006);
		return 1;
	}
	printf("PASSED: a release after a QPAIR_FREE that timed out clears Bus Master Enable\n");

	return 0;
}

/*
 * An ADMIN_CMD without a completion returns -ETIMEDOUT and fails the controller. A client of
 * libxnvme whose queue of events is full takes the failure after the queued events.
 */
static int
test_admin_timeout(struct upcie_ipc_conn *conn)
{
	const uint32_t smart = (0x02U << 16) | 0x01U;
	struct xnvme_dev_event ev = {0};
	int err, nasync = 0, last = 0, after;

	g_upcie_rte.self_served = 1;
	err = xnvme_be_upcie_ipc_client_init_connection(0, URI, NULL);
	g_upcie_rte.self_served = 0;
	if (err) {
		printf("FAILED: xnvme_be_upcie_ipc_client_init_connection(); err(%d)\n", err);
		return 1;
	}
	/* One more than the queue holds, so the last is dropped */
	for (int i = 0; i < 17; ++i) {
		fake_event(smart);
		xnvme_be_upcie_ipc_serve_poll();
		assert(fake_held());
	}

	upcie_ipc_conn_alive(conn);
	memset(&g_events, 0, sizeof(g_events));
	g_fake.mute = 1;
	err = admin(conn, 0x0A, NULL);
	upcie_ipc_conn_alive(conn);

	while (!xnvme_be_upcie_ipc_client_event_get(0, &ev)) {
		nasync += ev.kind == XNVME_DEV_EVENT_ASYNC;
		last = (int)ev.kind;
	}
	after = xnvme_be_upcie_ipc_client_event_get(0, &ev);
	g_upcie_rte.self_served = 1;
	xnvme_be_upcie_ipc_client_disconnect();
	g_upcie_rte.self_served = 0;

	if ((err != -ETIMEDOUT) || !device_event_is(UPCIE_IPC_DEVICE_EVENT_FAILED) ||
	    (nasync != 16) || (last != XNVME_DEV_EVENT_FAILED) || (after != -EAGAIN)) {
		printf("FAILED: an ADMIN_CMD without a completion err(%d), expected -ETIMEDOUT "
		       "and the controller failed; the client took %d events of 16, the last "
		       "kind(%d), expected %d\n",
		       err, nasync, last, XNVME_DEV_EVENT_FAILED);
		return 1;
	}
	printf("PASSED: an ADMIN_CMD without a completion returns -ETIMEDOUT and fails the "
	       "controller, and a client with a full queue of events takes the failure last\n");

	return 0;
}

/*
 * The kernel asks the device back: the clients are told, the device is closed, and the
 * controller takes no more commands. Removing it again does nothing.
 */
static int
test_ctrlr_gone(struct upcie_ipc_conn *conn)
{
	struct nvme_completion cpl = {0};
	int err, again;

	/* The notice of the removal of the other controller, which every client is sent */
	upcie_ipc_conn_alive(conn);
	memset(&g_events, 0, sizeof(g_events));

	/* The fake answers the shutdown, and ends before the removal unmaps BAR0 */
	g_fake.watch_sock = conn->sock;
	g_fake.notice_at_shutdown = -1;
	__atomic_store_n(&g_fake.watch, 1, __ATOMIC_RELEASE);
	err = xnvme_be_upcie_ipc_serve_ctrlr_gone(0);
	pthread_join(g_fake.thread, NULL);
	upcie_ipc_conn_alive(conn);
	again = xnvme_be_upcie_ipc_serve_ctrlr_gone(0);
	if (err || again || !g_fake.ctrl.removed || g_fake.ctrl.dev.func.bars[0].region ||
	    g_fake.notice_at_shutdown || !device_event_is(UPCIE_IPC_DEVICE_EVENT_REMOVED) ||
	    (admin(conn, 0x06, &cpl) != -ENODEV)) {
		printf("FAILED: removing a controller; err(%d) again(%d) removed(%d) notice at "
		       "shutdown(%d)\n",
		       err, again, g_fake.ctrl.removed, g_fake.notice_at_shutdown);
		return 1;
	}
	printf("PASSED: a removed controller is shut down before its clients are told, takes no "
	       "commands, and is closed\n");

	return 0;
}

/*
 * The kernel asks back a controller that did not fail, on which a client holds a queue pair:
 * the queue pair's memory is given back with the controller's, the client detaches, and
 * removing the controller from the server after it succeeds
 */
static int
test_ctrlr_gone_holding(void)
{
	struct nvme_ipc_admin_cmd a = {0};
	struct upcie_ipc_conn conn = {0};
	uint64_t used = heap_used();
	struct xnvme_dev_event ev = {0};
	uint32_t qid = 0, lost;
	int alloc, err, cmd, detach, removed, counted;

	/* A client of libxnvme, which counts the removal that takes its queues */
	g_upcie_rte.self_served = 1;
	assert(!xnvme_be_upcie_ipc_client_init_connection(0, URI2, NULL));
	g_upcie_rte.self_served = 0;
	lost = xnvme_be_upcie_ipc_client_lost(1);

	assert(!xnvme_be_upcie_ipc_serve_connect_local(&conn));
	conn.notice = on_notice;
	attach_to(&conn, 1);
	alloc = qpair_alloc_on(&conn, 1, &qid);

	g_fake2.stop = 1;
	pthread_join(g_fake2.thread, NULL);
	memset(&g_events, 0, sizeof(g_events));
	err = xnvme_be_upcie_ipc_serve_ctrlr_gone(1);
	upcie_ipc_conn_alive(&conn);
	a.cmd.opc = 0x06;
	cmd = request_on(&conn, 1, &a.hdr, NVME_IPC_OP_ADMIN_CMD, sizeof(a));
	detach = upcie_ipc_conn_detach(&conn, 1);
	while (!xnvme_be_upcie_ipc_client_event_get(1, &ev)) {
	}
	counted = xnvme_be_upcie_ipc_client_lost(1) == lost + 1;
	g_upcie_rte.self_served = 1;
	xnvme_be_upcie_ipc_client_disconnect();
	g_upcie_rte.self_served = 0;
	removed = xnvme_be_upcie_ipc_serve_ctrlr_remove(1);
	xnvme_be_upcie_ipc_serve_disconnect_local(&conn);

	/* Less than before the queue pair: the admin queue went with the controller */
	if (alloc || err || (cmd != -ENODEV) || detach || removed || (heap_used() >= used) ||
	    !device_event_is(UPCIE_IPC_DEVICE_EVENT_REMOVED) || !counted) {
		printf("FAILED: removing a controller a client holds a queue pair on; alloc(%d) "
		       "err(%d) admin(%d) detach(%d) remove(%d) heap used before(%" PRIu64
		       ") after(%" PRIu64 ") removal counted(%d)\n",
		       alloc, err, cmd, detach, removed, used, heap_used(), counted);
		return 1;
	}
	printf("PASSED: a removed controller gives back the queue pairs its clients held\n");

	return 0;
}

/*
 * A socket at the server's path that another process listens on and never accepts on, as one
 * bound there first: once its backlog is full, the client's connect returns rather than waits
 */
static int
test_connect_never_accepted(void)
{
	struct sockaddr_un addr = {.sun_family = AF_UNIX};
	int squat, held[8], nheld = 0, status = 0, waited_ms = 0;
	pid_t child;

	snprintf(addr.sun_path, sizeof(addr.sun_path), "/tmp/xnvme-unit-squat-%d.sock", getpid());
	unlink(addr.sun_path);
	squat = socket(AF_UNIX, SOCK_SEQPACKET, 0);
	assert(squat >= 0);
	assert(!bind(squat, (struct sockaddr *)&addr, sizeof(addr)));
	assert(!listen(squat, 0));
	while (nheld < (int)(sizeof(held) / sizeof(held[0]))) {
		held[nheld] = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0);
		assert(held[nheld] >= 0);
		if (connect(held[nheld], (struct sockaddr *)&addr, sizeof(addr))) {
			close(held[nheld]);
			break;
		}
		++nheld;
	}

	child = fork();
	assert(child >= 0);
	if (!child) {
		struct upcie_ipc_conn conn = {.sock = -1};

		_exit(-xnvme_be_upcie_ipc_client_conn_open(&conn, addr.sun_path, 0));
	}
	while (!waitpid(child, &status, WNOHANG) && (waited_ms < 5000)) {
		usleep(10 * 1000);
		waited_ms += 10;
	}
	if (waited_ms >= 5000) {
		kill(child, SIGKILL);
		waitpid(child, &status, 0);
	}

	for (int i = 0; i < nheld; ++i) {
		close(held[i]);
	}
	close(squat);
	unlink(addr.sun_path);

	if ((waited_ms >= 5000) || !WIFEXITED(status) || (WEXITSTATUS(status) != EAGAIN)) {
		printf("FAILED: connecting to a socket that never accepts; waited %d ms, "
		       "exit(%d)\n",
		       waited_ms, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
		return 1;
	}
	printf("PASSED: connecting to a socket that never accepts returns EAGAIN\n");

	return 0;
}

int
main(void)
{
	struct upcie_ipc_conn conn = {0};
	int failed = 0;

	/* The cases that fork would print what is buffered again */
	setvbuf(stdout, NULL, _IOLBF, 0);
	rte_up();
	fake_up(&g_fake, URI);
	fake_up(&g_fake2, URI2);

	assert(!xnvme_be_upcie_ipc_serve_local_start());
	assert(xnvme_be_upcie_ipc_serve_ctrlr_add(&g_fake.ctrl, URI) == 0);
	assert(xnvme_be_upcie_ipc_serve_ctrlr_add(&g_fake2.ctrl, URI2) == 1);

	failed += test_connect_never_accepted();
	connect_attach(&conn);
	conn.notice = on_notice;
	failed += test_aer_start();
	failed += test_ctrlr(&conn);
	failed += test_admin(&conn);
	failed += test_qpair(&conn);
	failed += test_release();
	failed += test_release_two();
	failed += test_dma_map_args(&conn);
	failed += test_qpair_alloc_enomem();
	failed += test_detach_holding();
	failed += test_aer_in_request(&conn);
	failed += test_aer_idle(&conn);
	failed += test_client_events();
	failed += test_client_attach_undone();
	failed += test_csts_fatal(&conn);
	failed += test_qpair_create_timeout(&conn);
	failed += test_qpair_delete_timeout(&conn);
	failed += test_reset(&conn);
	failed += test_release_timeout_reset(&conn);
	failed += test_release_after_stuck(&conn);
	// The controller is failed after it, for every client
	failed += test_admin_timeout(&conn);
	// Last: they stop the fakes and remove the controllers
	failed += test_ctrlr_gone_holding();
	failed += test_ctrlr_gone(&conn);
	xnvme_be_upcie_ipc_serve_disconnect_local(&conn);

	xnvme_be_upcie_ipc_serve_stop();
	close(g_fake.cfg);
	close(g_fake2.cfg);

	return failed ? 1 : 0;
}
