/*
 * Copyright (c) Intel Corporation.  All rights reserved.
 *
 * This software is available to you under the BSD license
 * below:
 *
 *     Redistribution and use in source and binary forms, with or
 *     without modification, are permitted provided that the following
 *     conditions are met:
 *
 *      - Redistributions of source code must retain the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer.
 *
 *      - Redistributions in binary form must reproduce the above
 *        copyright notice, this list of conditions and the following
 *        disclaimer in the documentation and/or other materials
 *        provided with the distribution.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
 * EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS
 * BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN
 * ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

/*
 * TODO: two more cases need a kill point inside fi_send, between the
 * reservation of the in-flight buffers and the post of the command.
 *
 *  - send_window: the sender is killed there after it discarded its
 *    claimed command queue slot, so only the reserved buffers leak and
 *    the receiver must get them back.
 *  - send_window_stuck: the sender is killed there with the slot still
 *    claimed and not committed.
 *
 * They cannot be written yet. The kill point can only come from a
 * test-only hook in the provider. The faithful kill leaves a claimed,
 * uncommitted slot in the receiver's ordered command queue, which blocks
 * every later sender. That is a known provider issue and it is not fixed.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <getopt.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>

#include <rdma/fabric.h>
#include <rdma/fi_cm.h>
#include <rdma/fi_domain.h>
#include <rdma/fi_endpoint.h>
#include <rdma/fi_errno.h>

#define BIG_SIZE	(4 << 20)
#define SMALL_SIZE	128
#define MAX_MSGS	8
#define PRIME_IDX	MAX_MSGS
#define PRIME_SIZE	8
#define NAME_MAX_LEN	256
#define TIMEOUT_MS	20000
#define SETTLE_READS	3000
#define SHM_DIR		"/dev/shm/"
#define DEFAULT_CYCLES	20
#define PROBE_MSGS	4

enum child_role {
	ROLE_HOLD,
	ROLE_FINISH,
};

struct ep_res {
	struct fi_info	*info;
	struct fid_fabric *fabric;
	struct fid_domain *domain;
	struct fid_av	*av;
	struct fid_cq	*cq;
	struct fid_ep	*ep;
	char		name[NAME_MAX_LEN];
};

struct child {
	pid_t		pid;
	int		fd;
	int		go_fd;
	int		posted;
	char		name[NAME_MAX_LEN];
};

struct test_case {
	const char	*name;
	const char	*desc;
	int		(*run)(void);
};

static struct ep_res res;
static struct fi_context2 ctx[MAX_MSGS + 1];
static char *rx_bufs[MAX_MSGS + 1];
static char *tx_buf;
static unsigned int cycles = DEFAULT_CYCLES;
static bool probed;

#define FAIL(...) do {				\
	printf("  error: " __VA_ARGS__);		\
	printf("\n");				\
	return -1;				\
} while (0)

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static unsigned char pattern(int seed, size_t pos)
{
	return (pos + (pos >> 8) * 13 + seed * 29) & 0xff;
}

static void fill(char *buf, size_t len, int seed)
{
	size_t i;

	for (i = 0; i < len; i++)
		buf[i] = pattern(seed, i);
}

static bool check(const char *buf, size_t len, int seed)
{
	size_t i;

	for (i = 0; i < len; i++) {
		if ((unsigned char) buf[i] != pattern(seed, i))
			return false;
	}
	return true;
}

static void close_res(void)
{
	if (res.ep)
		fi_close(&res.ep->fid);
	if (res.cq)
		fi_close(&res.cq->fid);
	if (res.av)
		fi_close(&res.av->fid);
	if (res.domain)
		fi_close(&res.domain->fid);
	if (res.fabric)
		fi_close(&res.fabric->fid);
	if (res.info)
		fi_freeinfo(res.info);
	memset(&res, 0, sizeof(res));
}

static int open_res(void)
{
	struct fi_info *hints;
	struct fi_cq_attr cq_attr = {.format = FI_CQ_FORMAT_MSG,
				     .wait_obj = FI_WAIT_NONE};
	struct fi_av_attr av_attr = {.type = FI_AV_TABLE};
	size_t len = sizeof(res.name);
	int ret;

	hints = fi_allocinfo();
	if (!hints)
		return -FI_ENOMEM;

	hints->ep_attr->type = FI_EP_RDM;
	hints->caps = FI_MSG;
	hints->mode = FI_CONTEXT | FI_CONTEXT2;
	hints->fabric_attr->prov_name = strdup("shm");
	hints->addr_format = FI_ADDR_STR;

	ret = fi_getinfo(FI_VERSION(1, 21), NULL, NULL, 0, hints, &res.info);
	fi_freeinfo(hints);
	if (ret)
		return ret;

	ret = fi_fabric(res.info->fabric_attr, &res.fabric, NULL);
	if (ret)
		return ret;
	ret = fi_domain(res.fabric, res.info, &res.domain, NULL);
	if (ret)
		return ret;
	ret = fi_av_open(res.domain, &av_attr, &res.av, NULL);
	if (ret)
		return ret;
	cq_attr.size = 4 * MAX_MSGS;
	ret = fi_cq_open(res.domain, &cq_attr, &res.cq, NULL);
	if (ret)
		return ret;
	ret = fi_endpoint(res.domain, res.info, &res.ep, NULL);
	if (ret)
		return ret;
	ret = fi_ep_bind(res.ep, &res.av->fid, 0);
	if (ret)
		return ret;
	ret = fi_ep_bind(res.ep, &res.cq->fid, FI_SEND | FI_RECV);
	if (ret)
		return ret;
	ret = fi_enable(res.ep);
	if (ret)
		return ret;
	return fi_getname(&res.ep->fid, res.name, &len);
}

enum progress_result {
	PROG_NONE,
	PROG_OK,
	PROG_ERR,
};

struct completion {
	int		idx;
	int		err;
	bool		is_recv;
};

static int ctx_index(void *context)
{
	if (!context)
		return -1;
	return (struct fi_context2 *) context - ctx;
}

static int poll_cq(struct completion *comp)
{
	struct fi_cq_msg_entry entry;
	struct fi_cq_err_entry err_entry = {0};
	ssize_t ret;

	ret = fi_cq_read(res.cq, &entry, 1);
	if (ret == 1) {
		comp->idx = ctx_index(entry.op_context);
		comp->err = 0;
		comp->is_recv = entry.flags & FI_RECV;
		return PROG_OK;
	}
	if (ret == -FI_EAGAIN)
		return PROG_NONE;
	if (ret == -FI_EAVAIL) {
		ret = fi_cq_readerr(res.cq, &err_entry, 0);
		if (ret < 0)
			return PROG_NONE;
		comp->idx = ctx_index(err_entry.op_context);
		comp->err = err_entry.err < 0 ? -err_entry.err : err_entry.err;
		comp->is_recv = err_entry.flags & FI_RECV;
		return PROG_ERR;
	}
	return PROG_NONE;
}

static void progress(unsigned int reads)
{
	struct completion comp;
	unsigned int i;

	for (i = 0; i < reads; i++)
		poll_cq(&comp);
}

static int post_recv(int idx, size_t len)
{
	memset(rx_bufs[idx], 0, len);
	return fi_recv(res.ep, rx_bufs[idx], len, NULL, FI_ADDR_UNSPEC,
		       &ctx[idx]);
}

static int post_recvs(int count, size_t len)
{
	int i, ret;

	for (i = 0; i < count; i++) {
		ret = post_recv(i, len);
		if (ret)
			return ret;
	}
	return 0;
}

static int read_line(int fd, char *buf, size_t len)
{
	size_t used = 0;

	while (used < len - 1) {
		struct pollfd pfd = {.fd = fd, .events = POLLIN};

		if (poll(&pfd, 1, TIMEOUT_MS) <= 0)
			return -1;
		if (read(fd, buf + used, 1) != 1)
			break;
		if (buf[used++] == '\n')
			break;
	}
	buf[used] = 0;
	return used ? 0 : -1;
}

static int spawn(enum child_role role, int seed, int count, size_t size,
		 struct child *child)
{
	int fds[2], go[2];
	char args[4][32];
	char *argv[10];
	char buf[NAME_MAX_LEN + 16];
	pid_t pid;

	if (pipe(fds) || pipe(go))
		return -errno;
	pid = fork();
	if (pid < 0)
		return -errno;
	if (pid == 0) {
		close(fds[0]);
		close(go[1]);
		dup2(fds[1], STDOUT_FILENO);
		dup2(go[0], STDIN_FILENO);
		close(fds[1]);
		close(go[0]);
		snprintf(args[0], sizeof(args[0]), "%d", role);
		snprintf(args[1], sizeof(args[1]), "%d", seed);
		snprintf(args[2], sizeof(args[2]), "%d", count);
		snprintf(args[3], sizeof(args[3]), "%zu", size);
		argv[0] = (char *) "fi_shm_dead_peer";
		argv[1] = (char *) "--child";
		argv[2] = args[0];
		argv[3] = args[1];
		argv[4] = args[2];
		argv[5] = args[3];
		argv[6] = res.name;
		argv[7] = NULL;
		execv("/proc/self/exe", argv);
		_exit(127);
	}
	close(fds[1]);
	close(go[0]);
	child->pid = pid;
	child->fd = fds[0];
	child->go_fd = go[1];
	child->posted = -1;
	child->name[0] = 0;

	if (read_line(fds[0], buf, sizeof(buf)) ||
	    sscanf(buf, "NAME %255s", child->name) != 1)
		child->name[0] = 0;
	return 0;
}

static int wait_posted(struct child *child)
{
	char buf[64];

	if (read_line(child->fd, buf, sizeof(buf)))
		return -1;
	printf("  sender said: %s", buf);
	if (sscanf(buf, "POSTED %d", &child->posted) != 1)
		child->posted = 0;
	return 0;
}

static void remove_region(struct child *child)
{
	char path[NAME_MAX_LEN + 16];

	if (!child->name[0])
		return;
	snprintf(path, sizeof(path), SHM_DIR "%s", child->name);
	unlink(path);
}

static void reap(struct child *child, bool kill_it, int *status)
{
	int st;

	if (kill_it)
		kill(child->pid, SIGKILL);
	waitpid(child->pid, &st, 0);
	if (status)
		*status = st;
	close(child->fd);
	close(child->go_fd);
	remove_region(child);
	child->pid = 0;
}

static int wait_exit(struct child *child, int *status)
{
	uint64_t start = now_ms();
	int st;

	while (now_ms() - start < TIMEOUT_MS) {
		if (waitpid(child->pid, &st, WNOHANG) == child->pid) {
			*status = st;
			close(child->fd);
			close(child->go_fd);
			remove_region(child);
			child->pid = 0;
			return 0;
		}
		progress(16);
	}
	return -1;
}

static int wait_ready(struct child *child)
{
	struct completion comp;
	uint64_t start = now_ms();
	char buf[64];
	bool primed = false;

	while (!primed && now_ms() - start < TIMEOUT_MS) {
		if (poll_cq(&comp) != PROG_NONE && comp.idx == PRIME_IDX)
			primed = true;
	}
	if (!primed || read_line(child->fd, buf, sizeof(buf)) ||
	    strncmp(buf, "READY", 5))
		return -1;
	return 0;
}

static int spawn_ready(enum child_role role, int seed, int count, size_t size,
		       struct child *child)
{
	int ret;

	ret = fi_recv(res.ep, rx_bufs[PRIME_IDX], PRIME_SIZE, NULL,
		      FI_ADDR_UNSPEC, &ctx[PRIME_IDX]);
	if (ret)
		return ret;
	ret = spawn(role, seed, count, size, child);
	if (ret)
		return ret;
	if (wait_ready(child)) {
		reap(child, true, NULL);
		return -FI_ETIMEDOUT;
	}
	return 0;
}

static void go(struct child *child)
{
	if (write(child->go_fd, "GO\n", 3) != 3)
		printf("  unable to release the sender\n");
}

struct tally {
	int	ok;
	int	err;
	int	other;
	int	done_mask;
	int	ok_mask;
};

static int collect(int expected, struct tally *t, bool check_data, int seed,
		   size_t len)
{
	struct completion comp;
	uint64_t start = now_ms();
	int got = 0, ret;

	memset(t, 0, sizeof(*t));
	while (got < expected && now_ms() - start < TIMEOUT_MS) {
		ret = poll_cq(&comp);
		if (ret == PROG_NONE)
			continue;
		if (!comp.is_recv || comp.idx < 0)
			continue;
		got++;
		t->done_mask |= 1 << comp.idx;
		if (ret == PROG_ERR) {
			if (comp.err == FI_ECONNRESET)
				t->err++;
			else
				t->other++;
		} else if (check_data &&
			   !check(rx_bufs[comp.idx], len, seed)) {
			t->other++;
		} else {
			t->ok++;
			t->ok_mask |= 1 << comp.idx;
		}
	}
	return got == expected ? 0 : -1;
}

static int probe(void)
{
	struct child child;
	struct tally t;
	int status, ret;

	probed = true;
	ret = spawn_ready(ROLE_FINISH, 99, PROBE_MSGS, BIG_SIZE, &child);
	if (ret)
		FAIL("probe: unable to start a new sender (%d)", ret);
	ret = post_recvs(PROBE_MSGS, BIG_SIZE);
	if (ret)
		FAIL("probe: unable to post receives (%d)", ret);
	go(&child);
	if (collect(PROBE_MSGS, &t, true, 99, BIG_SIZE)) {
		reap(&child, true, NULL);
		FAIL("probe: only %d of %d messages arrived, the receiver is "
		     "wedged or has run out of resources",
		     t.ok + t.err + t.other, PROBE_MSGS);
	}
	if (t.ok != PROBE_MSGS) {
		reap(&child, true, NULL);
		FAIL("probe: %d messages arrived corrupted or with an error",
		     PROBE_MSGS - t.ok);
	}
	if (wait_exit(&child, &status)) {
		reap(&child, true, NULL);
		FAIL("probe: the sender never completed");
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		FAIL("probe: the sender failed (status 0x%x)", status);
	printf("  probe: a new sender delivered %d messages with correct "
	       "data\n", PROBE_MSGS);
	return 0;
}

static void cancel_unused(int posted, int done_mask)
{
	struct completion comp;
	uint64_t start = now_ms();
	int i, pending = 0;

	for (i = 0; i < posted; i++) {
		if (done_mask & (1 << i))
			continue;
		fi_cancel(&res.ep->fid, &ctx[i]);
		pending++;
	}
	while (pending && now_ms() - start < TIMEOUT_MS) {
		if (poll_cq(&comp) == PROG_ERR && comp.err == FI_ECANCELED)
			pending--;
	}
}

static int run_hold_case(int msgs, int progress_before, bool unexpected,
			 bool post_late)
{
	struct child child;
	struct tally t;
	int ret;

	ret = spawn_ready(ROLE_HOLD, 7, msgs, BIG_SIZE, &child);
	if (ret)
		FAIL("unable to start the sender (%d)", ret);
	if (!unexpected && !post_late) {
		ret = post_recvs(msgs, BIG_SIZE);
		if (ret)
			FAIL("unable to post receives (%d)", ret);
	}
	go(&child);
	if (wait_posted(&child) || child.posted < 1) {
		reap(&child, true, NULL);
		FAIL("the sender did not post a message (posted %d)",
		     child.posted);
	}
	if (progress_before)
		progress(progress_before);
	reap(&child, true, NULL);

	if (post_late) {
		progress(SETTLE_READS);
		ret = post_recvs(child.posted, BIG_SIZE);
		if (ret)
			FAIL("unable to post receives (%d)", ret);
	}
	if (collect(child.posted, &t, false, 0, 0))
		FAIL("only %d of %d aborted receives were reported",
		     t.ok + t.err + t.other, child.posted);
	cancel_unused(post_late ? child.posted : msgs, t.done_mask);
	if (t.err != child.posted)
		FAIL("expected %d FI_ECONNRESET completions, got %d "
		     "(%d delivered, %d other errors)", child.posted, t.err,
		     t.ok, t.other);
	printf("  receiver: %d receives completed with FI_ECONNRESET\n",
	       t.err);
	return 0;
}

static int case_unstarted(void)
{
	return run_hold_case(1, 0, false, false);
}

static int case_midway(void)
{
	return run_hold_case(1, SETTLE_READS, false, false);
}

static int case_multi(void)
{
	return run_hold_case(4, SETTLE_READS, false, false);
}

static int case_unexpected(void)
{
	return run_hold_case(1, SETTLE_READS, true, true);
}

static int case_idle(void)
{
	struct child child;
	struct tally t;
	int ret;

	ret = spawn_ready(ROLE_HOLD, 5, 1, SMALL_SIZE, &child);
	if (ret)
		FAIL("unable to start the sender (%d)", ret);
	ret = post_recv(0, SMALL_SIZE);
	if (ret)
		FAIL("unable to post a receive (%d)", ret);
	go(&child);
	if (wait_posted(&child) || child.posted != 1) {
		reap(&child, true, NULL);
		FAIL("the sender did not post the message");
	}
	reap(&child, true, NULL);
	if (collect(1, &t, true, 5, SMALL_SIZE) || t.ok != 1)
		FAIL("a message posted before the sender died was lost");
	progress(SETTLE_READS);
	printf("  receiver: the message was delivered with correct data\n");
	return 0;
}

static int case_survivor(void)
{
	struct child dying, live;
	struct tally t;
	int status, ret, idx;

	ret = spawn_ready(ROLE_HOLD, 7, 1, BIG_SIZE, &dying);
	if (ret)
		FAIL("unable to start the first sender (%d)", ret);
	ret = spawn_ready(ROLE_FINISH, 3, 1, BIG_SIZE, &live);
	if (ret) {
		reap(&dying, true, NULL);
		FAIL("unable to start the second sender (%d)", ret);
	}
	ret = post_recvs(2, BIG_SIZE);
	if (ret)
		FAIL("unable to post receives (%d)", ret);
	go(&dying);
	if (wait_posted(&dying) || dying.posted != 1) {
		reap(&dying, true, NULL);
		reap(&live, true, NULL);
		FAIL("the first sender did not post a message");
	}
	go(&live);
	reap(&dying, true, NULL);

	if (collect(2, &t, false, 0, 0)) {
		reap(&live, true, NULL);
		FAIL("only %d of 2 receives were reported",
		     t.ok + t.err + t.other);
	}
	if (t.err != 1 || t.ok != 1 || t.other) {
		reap(&live, true, NULL);
		FAIL("expected one delivery and one FI_ECONNRESET, got %d "
		     "and %d (%d other)", t.ok, t.err, t.other);
	}
	for (idx = 0; idx < 2 && !(t.ok_mask & (1 << idx)); idx++)
		;
	if (idx == 2 || !check(rx_bufs[idx], BIG_SIZE, 3)) {
		reap(&live, true, NULL);
		FAIL("the surviving sender's message is missing or corrupted");
	}
	if (wait_exit(&live, &status)) {
		reap(&live, true, NULL);
		FAIL("the surviving sender never completed");
	}
	if (!WIFEXITED(status) || WEXITSTATUS(status))
		FAIL("the surviving sender failed (status 0x%x)", status);
	printf("  receiver: 1 message delivered with correct data, 1 receive "
	       "completed with FI_ECONNRESET\n");
	return 0;
}

static const struct test_case cases[] = {
	{"unstarted", "sender dies before the receiver starts its message",
	 case_unstarted},
	{"midway", "sender dies between the batches of a started message",
	 case_midway},
	{"multi", "sender dies with several messages in flight",
	 case_multi},
	{"unexpected", "sender dies with its message staged as unexpected",
	 case_unexpected},
	{"idle", "sender dies after posting a message that needs no "
	 "large message state",
	 case_idle},
	{"survivor", "one of two senders dies, the other must complete",
	 case_survivor},
};

#define NUM_CASES (sizeof(cases) / sizeof(cases[0]))

static int child_main(int role, int seed, int count, size_t size,
		      const char *peer_name)
{
	struct fi_context2 sctx[MAX_MSGS];
	struct completion comp;
	fi_addr_t peer;
	uint64_t start;
	int posted = 0, done = 0, ret;
	char line[16];
	char *prime;
	ssize_t sret;

	ret = open_res();
	if (ret) {
		fprintf(stderr, "sender: open failed: %s\n",
			fi_strerror(-ret));
		return 2;
	}
	ret = fi_av_insert(res.av, peer_name, 1, &peer, 0, NULL);
	if (ret != 1) {
		fprintf(stderr, "sender: unable to insert %s (%d)\n",
			peer_name, ret);
		return 3;
	}
	tx_buf = malloc(size);
	if (!tx_buf)
		return 4;
	fill(tx_buf, size, seed);

	printf("NAME %s\n", res.name);
	fflush(stdout);

	prime = malloc(PRIME_SIZE);
	if (!prime)
		return 4;
	start = now_ms();
	do {
		sret = fi_send(res.ep, prime, PRIME_SIZE, NULL, peer, &sctx[0]);
		if (sret == -FI_EAGAIN)
			poll_cq(&comp);
	} while (sret == -FI_EAGAIN && now_ms() - start < TIMEOUT_MS / 2);
	if (sret) {
		fprintf(stderr, "sender: priming send failed: %s\n",
			fi_strerror(-sret));
		return 5;
	}
	while (now_ms() - start < TIMEOUT_MS / 2) {
		if (poll_cq(&comp) == PROG_OK && !comp.is_recv)
			break;
	}
	printf("READY\n");
	fflush(stdout);
	if (!fgets(line, sizeof(line), stdin))
		return 7;

	start = now_ms();
	while (posted < count) {
		sret = fi_send(res.ep, tx_buf, size, NULL, peer,
			       &sctx[posted]);
		if (sret == -FI_EAGAIN && role == ROLE_FINISH &&
		    now_ms() - start < TIMEOUT_MS) {
			if (poll_cq(&comp) == PROG_OK && !comp.is_recv)
				done++;
			continue;
		}
		if (sret == -FI_EAGAIN)
			break;
		if (sret) {
			fprintf(stderr, "sender: fi_send failed: %s\n",
				fi_strerror(-sret));
			return 5;
		}
		posted++;
	}
	printf("POSTED %d\n", posted);
	fflush(stdout);

	if (role == ROLE_HOLD) {
		pause();
		return 0;
	}

	start = now_ms();
	while (done < posted && now_ms() - start < TIMEOUT_MS) {
		if (poll_cq(&comp) == PROG_OK && !comp.is_recv)
			done++;
	}
	close_res();
	return done == posted ? 0 : 6;
}

static int parse_cases(char *list, bool *selected)
{
	char *tok;
	size_t i;

	for (tok = strtok(list, ","); tok; tok = strtok(NULL, ",")) {
		for (i = 0; i < NUM_CASES; i++) {
			if (!strcmp(tok, cases[i].name)) {
				selected[i] = true;
				break;
			}
		}
		if (i == NUM_CASES) {
			fprintf(stderr, "unknown case %s\n", tok);
			return -1;
		}
	}
	return 0;
}

static void usage(const char *prog)
{
	size_t i;

	printf("usage: %s [-t <cases>] [-I <cycles>]\n\n"
	       "Kill a sender while it has messages in flight to this "
	       "receiver and check that the shm provider notices and reports "
	       "the aborted receives. After every case a new sender must "
	       "still be able to deliver large messages with correct data.\n\n"
	       "  -t <cases>   comma separated cases to run (default: all)\n"
	       "  -I <cycles>  run the selected cases this many times against "
	       "the same receiver (default: %d)\n\n"
	       "cases:\n", prog, DEFAULT_CYCLES);
	for (i = 0; i < NUM_CASES; i++)
		printf("  %-18s %s\n", cases[i].name, cases[i].desc);
}

static int run(bool *selected)
{
	unsigned int cycle;
	size_t i;
	int ret, failed = 0, ran = 0;

	for (cycle = 0; cycle < cycles && !failed; cycle++) {
		for (i = 0; i < NUM_CASES && !failed; i++) {
			if (!selected[i])
				continue;
			probed = false;
			printf("cycle %u %s\n", cycle, cases[i].name);
			fflush(stdout);
			ret = cases[i].run();
			if (!ret && !probed)
				ret = probe();
			ran++;
			printf(ret ? "  FAIL\n" : "  PASS\n");
			if (ret) {
				printf("case %s failed in cycle %u\n",
				       cases[i].name, cycle);
				failed = 1;
			}
		}
	}
	printf("%s: %d case runs\n", failed ? "FAILED" : "PASSED", ran);
	return failed;
}

int main(int argc, char **argv)
{
	bool selected[NUM_CASES] = {0};
	bool any = false;
	size_t i;
	int op, ret, rx_ret;

	setvbuf(stdout, NULL, _IOLBF, 0);
	setenv("FI_SHM_DISABLE_CMA", "1", 1);

	if (argc == 7 && !strcmp(argv[1], "--child"))
		return child_main(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]),
				  strtoull(argv[5], NULL, 10), argv[6]);

	while ((op = getopt(argc, argv, "ht:I:")) != -1) {
		switch (op) {
		case 't':
			if (parse_cases(optarg, selected))
				return EXIT_FAILURE;
			any = true;
			break;
		case 'I':
			cycles = strtoul(optarg, NULL, 10);
			if (!cycles) {
				fprintf(stderr, "-I must be at least 1\n");
				return EXIT_FAILURE;
			}
			break;
		default:
			usage(argv[0]);
			return EXIT_FAILURE;
		}
	}
	if (!any) {
		for (i = 0; i < NUM_CASES; i++)
			selected[i] = true;
	}

	tx_buf = NULL;
	for (i = 0; i <= MAX_MSGS; i++) {
		rx_bufs[i] = malloc(i == PRIME_IDX ? PRIME_SIZE : BIG_SIZE);
		if (!rx_bufs[i])
			return EXIT_FAILURE;
	}

	rx_ret = open_res();
	if (rx_ret) {
		printf("unable to open the shm provider: %s\n",
		       fi_strerror(-rx_ret));
		return EXIT_FAILURE;
	}

	ret = run(selected);
	close_res();
	return ret ? EXIT_FAILURE : EXIT_SUCCESS;
}
