#define _GNU_SOURCE
#include <assert.h>
#include <netinet/in.h>
#include <infiniband/verbs.h>
#include <sys/wait.h>
static struct ibv_qp *mock_create(struct ibv_pd *, struct ibv_qp_init_attr *);
static int mock_modify(struct ibv_qp *, struct ibv_qp_attr *, int);
static int mock_destroy(struct ibv_qp *);
static struct ibv_mr *mock_register(struct ibv_pd *, void *, size_t, int);
static int mock_deregister(struct ibv_mr *);
#define ibv_create_qp mock_create
#define ibv_modify_qp mock_modify
#define ibv_destroy_qp mock_destroy
#undef ibv_reg_mr
#define ibv_reg_mr mock_register
#define ibv_dereg_mr mock_deregister
#define main benchmark_cli
#include "../cmtime_tcp.c"
#undef main

static unsigned int qps, mrs, registrations, fail_registration;
static uint32_t expected_size;
unsigned int get_random(void) { return 123; }
static struct ibv_qp *mock_create(struct ibv_pd *pd, struct ibv_qp_init_attr *attributes)
{
	(void)pd;
	assert(attributes->qp_type == IBV_QPT_RC);
	assert(attributes->sq_sig_all == 1);
	struct ibv_qp *qp = calloc(1, sizeof(*qp));
	assert(qp);
	qp->qp_num = ++qps;
	return qp;
}
static int mock_modify(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask)
{
	assert(qp && (mask & IBV_QP_STATE));
	if (attr->qp_state == IBV_QPS_INIT)
		assert(attr->qp_access_flags == (expected_size ? SEGMENT_ACCESS : 0));
	return 0;
}
static int mock_destroy(struct ibv_qp *qp)
{
	assert(qps);
	qps--;
	free(qp);
	return 0;
}
static struct ibv_mr *mock_register(struct ibv_pd *pd, void *buffer, size_t size, int flags)
{
	(void)pd;
	assert(size == expected_size && (uintptr_t)buffer % 4096 == 0);
	assert(flags == (SEGMENT_ACCESS | IBV_ACCESS_LOCAL_WRITE));
	for (size_t i = 0; i < size; i++)
		assert(!((unsigned char *)buffer)[i]);
	if (++registrations == fail_registration) {
		errno = ENOMEM;
		return NULL;
	}
	struct ibv_mr *mr = calloc(1, sizeof(*mr));
	assert(mr);
	mr->rkey = ++mrs;
	return mr;
}
static int mock_deregister(struct ibv_mr *mr)
{
	assert(mrs);
	mrs--;
	free(mr);
	return 0;
}

static void run_peer(int fd, bool client, unsigned int count, uint32_t size, bool per_qp, const char *scenario)
{
	struct endpoint ep = { .segment_bytes = size, .page_size = 4096, .seg_pre_qp = per_qp,
		.local = { .magic = htonl(!size ? PROTOCOL_MAGIC :
			(per_qp ? SEGMENT_PROTOCOL_MAGIC : SHARED_SEGMENT_PROTOCOL_MAGIC)),
			.count = htonl(count), .addressing = htonl(IB_LID),
			.mtu = htonl(IBV_MTU_1024), .lid = htonl(1) } };
	struct timing timing[STEP_COUNT] = {};
	uint64_t samples[STEP_COUNT][130] = {};
	for (int i = 0; i < STEP_COUNT; i++)
		timing[i].raw_ns = samples[i];
	int settings_status = exchange_ports(fd, client, &ep);
	if (!strcmp(scenario, "size-mismatch") || !strcmp(scenario, "legacy-mismatch") ||
	    !strcmp(scenario, "layout-mismatch")) {
		assert(settings_status == -1);
		return;
	}
	assert(settings_status == 0);
	expected_size = size * (per_qp ? 1 : count);
	unsigned int segment_count = size && count ? (per_qp ? count : 1) : 0;
	if (client && !strcmp(scenario, "register-failure"))
		fail_registration = per_qp ? 2 : 1;
	int status = run_batch(fd, client, &ep, count, timing);
	assert(qps == 0 && mrs == 0);
	if (!strcmp(scenario, "register-failure")) {
		assert(status == -1);
		assert(!client || (registrations == fail_registration &&
				 timing[DEREGISTER_MR].samples == fail_registration - 1 &&
				 timing[FREE_SEG_BUFFER].samples == segment_count));
		return;
	}
	assert(status == 0);
	assert(timing[CREATE_QP].samples == count);
	assert(timing[REGISTER_MR].samples == segment_count);
	assert(timing[DEREGISTER_MR].samples == segment_count);
	assert(timing[FREE_SEG_BUFFER].samples == segment_count);
	assert(timing[FULL_CONNECT].total >= timing[SYNC_REGISTER_SEG].total +
	       timing[EXCHANGE_SEGMENTS].total + timing[PEER_READY].total);
	assert((timing[EXCHANGE_SEGMENTS].total > 0) == (size && count));
	show_results(client, count, true, size, per_qp, timing);
}

int main(int argc, char **argv)
{
	assert(argc == 6);
	unsigned int count = atoi(argv[1]);
	unsigned int size = atoi(argv[2]);
	bool per_qp = atoi(argv[5]);
	assert(count <= 130);
	int sockets[2], status;
	assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
	pid_t child = fork();
	assert(child >= 0);
	if (!child) {
		close(sockets[0]);
		assert(freopen(argv[4], "w", stdout));
		if (!strcmp(argv[3], "size-mismatch"))
			size += 4096;
		if (!strcmp(argv[3], "legacy-mismatch"))
			size = 0;
		if (!strcmp(argv[3], "layout-mismatch"))
			per_qp = !per_qp;
		run_peer(sockets[1], false, count, size, per_qp, argv[3]);
		close(sockets[1]);
		return 0;
	}
	close(sockets[1]);
	run_peer(sockets[0], true, count, size, per_qp, argv[3]);
	close(sockets[0]);
	assert(waitpid(child, &status, 0) == child);
	assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
	return 0;
}
