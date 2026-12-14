/* Exercise real CM timing boundaries with a deterministic clock and mock verbs. */
#define _GNU_SOURCE
#include <assert.h>
#include <time.h>
#include <stdint.h>
static uint64_t clock_ns = 1000000000;
static int test_clock(clockid_t id, struct timespec *now)
{
	assert(id == CLOCK_MONOTONIC);
	now->tv_sec = clock_ns / 1000000000;
	now->tv_nsec = clock_ns % 1000000000;
	clock_ns += 1000;
	return 0;
}
#define clock_gettime test_clock
#define ibv_create_qp test_create_qp
#define ibv_modify_qp test_modify_qp
#define rdma_init_qp_attr test_init_attr
#define rdma_establish test_establish
#define rdma_connect test_connect
#define rdma_accept test_accept
#define rdma_ack_cm_event test_ack
#define wq_insert test_enqueue
#define main cmtime_program
#include "../cmtime.c"
#undef main

struct ibv_qp *test_create_qp(struct ibv_pd *domain, struct ibv_qp_init_attr *attr)
{
	(void)domain;
	assert(attr->cap.max_send_wr == 1 && attr->sq_sig_all == 1);
	clock_ns += 100000;
	return calloc(1, sizeof(struct ibv_qp));
}
int test_modify_qp(struct ibv_qp *qp, struct ibv_qp_attr *attr, int mask)
{
	assert(qp && (mask & IBV_QP_STATE));
	(void)attr;
	clock_ns += 100000;
	return 0;
}
int test_init_attr(struct rdma_cm_id *id, struct ibv_qp_attr *attr, int *mask)
{
	(void)id; (void)attr;
	*mask = IBV_QP_STATE;
	return 0;
}
int test_establish(struct rdma_cm_id *id) { (void)id; return 0; }
int test_ack(struct rdma_cm_event *event) { assert(event); return 0; }
int test_connect(struct rdma_cm_id *id, struct rdma_conn_param *param)
{
	assert(id && param);
	clock_ns += 2000;
	return 0;
}
int test_accept(struct rdma_cm_id *id, struct rdma_conn_param *param)
{
	assert(id && param);
	clock_ns += 3000;
	return 0;
}
void test_enqueue(struct work_queue *queue, struct work_item *item,
		  void (*handler)(struct work_item *))
{
	(void)queue;
	item->work_handler = handler;
}
int main(int argc, char **argv)
{
	assert(argc == 2);
	num_conns = 2;
	role = atoi(argv[1]) ? role_listen : role_connect;
	conns = calloc(num_conns, sizeof(*conns));
	pd = (void *)1;
	shared_receive = true;
	/* Keep verbs initialization outside create_qp in this hardware-free test. */
	cq = (void *)1;
	srq = (void *)1;
	struct rdma_addrinfo address = {};
	rai = &address;
	if (role == role_connect) {
		start_time(STEP_FULL_CONNECT);
		for (uint32_t i = 0; i < num_conns; i++)
			start_perf(&conns[i], STEP_FULL_CONNECT);
	}
	for (uint32_t i = 0; i < num_conns; i++) {
		struct conn *c = &conns[i];
		c->id = calloc(1, sizeof(*c->id));
		c->id->context = c;
		if (role == role_connect) {
			create_qp(&c->work);
			modify_qp(c, IBV_QPS_INIT, STEP_INIT_QP_ATTR);
		}
	}
	if (role == role_connect) {
		start_time(STEP_CONNECT);
		for (uint32_t i = 0; i < num_conns; i++)
			connect_qp(&conns[i]);
		clock_ns += 20000000;
	}
	for (uint32_t i = 0; i < num_conns; i++) {
		struct conn *c = &conns[i];
		struct rdma_cm_event event = {};
		if (role == role_connect) {
			event.event = RDMA_CM_EVENT_CONNECT_RESPONSE;
		} else {
			event.event = RDMA_CM_EVENT_CONNECT_REQUEST;
		}
		cma_handler(c->id, &event);
		clock_ns += 5000000;
		assert(c->work.work_handler);
		c->work.work_handler(&c->work);
		if (role == role_listen) {
			event.event = RDMA_CM_EVENT_ESTABLISHED;
			cma_handler(c->id, &event);
		}
		enum step call = role == role_connect ? STEP_CONNECT_CALL : STEP_ACCEPT_CALL;
		enum step queue = role == role_connect ? STEP_RESPONSE_QUEUE : STEP_REQUEST_QUEUE;
		uint64_t call_ns = c->trace_ns[call][1] - c->trace_ns[call][0];
		assert(call_ns == (role == role_connect ? 3000 : 4000));
		assert(c->trace_ns[queue][1] - c->trace_ns[queue][0] == 5001000);
		assert(c->trace_ns[STEP_CONNECT][1] - c->trace_ns[STEP_CONNECT][0] > 5000000);
	}
	if (role == role_connect) {
		end_time(STEP_CONNECT);
		end_time(STEP_FULL_CONNECT);
		const enum step windows[] = { STEP_FULL_CONNECT, STEP_CONNECT };
		for (size_t j = 0; j < sizeof(windows) / sizeof(windows[0]); j++) {
			enum step step = windows[j];
			uint64_t wall = trace_ns[step][1] - trace_ns[step][0];
			uint64_t sum = 0;
			for (uint32_t i = 0; i < num_conns; i++)
				sum += conns[i].trace_ns[step][1] - conns[i].trace_ns[step][0];
			assert(sum > wall && wall > 30000000);
		}
	}
	endpoint_ready_ns = gettime_ns();
	show_trace();
	for (uint32_t i = 0; i < num_conns; i++) {
		free(conns[i].qp);
		free(conns[i].id);
	}
	free(conns);
	return 0;
}
