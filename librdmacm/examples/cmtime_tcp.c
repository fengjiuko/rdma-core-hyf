/* GPLv2 or OpenIB.org BSD (MIT) See COPYING file */

#define _GNU_SOURCE

#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include <ccan/minmax.h>
#include <infiniband/verbs.h>
#include <util/util.h>

#include "common.h"

#define PROTOCOL_MAGIC 0x434d5431 /* CMT1 */
#define SEGMENT_PROTOCOL_MAGIC 0x434d5432 /* CMT2 */
#define SHARED_SEGMENT_PROTOCOL_MAGIC 0x434d5433 /* CMT3 */
#define QP_FIELD_MAX 0xffffff
#define SEGMENT_ACCESS (IBV_ACCESS_REMOTE_READ | IBV_ACCESS_REMOTE_WRITE)

enum addressing {
	IB_LID,
	IB_GLOBAL,
	ROCE_V1,
	ROCE_V2,
};

struct wire_port {
	uint32_t magic;
	uint32_t count;
	uint32_t addressing;
	uint32_t mtu;
	uint32_t lid;
	uint8_t gid[16];
};

struct wire_qp {
	uint32_t qpn;
	uint32_t psn;
};

struct wire_segment {
	uint64_t address;
	uint32_t rkey;
	uint32_t length;
};

struct local_segment {
	void *buffer;
	struct ibv_mr *mr;
};

_Static_assert(sizeof(struct wire_port) == 36, "unexpected port wire size");
_Static_assert(sizeof(struct wire_qp) == 8, "unexpected QP wire size");
_Static_assert(sizeof(struct wire_segment) == 16, "unexpected segment wire size");

struct endpoint {
	struct ibv_context *context;
	struct ibv_pd *pd;
	struct ibv_cq *cq;
	struct ibv_srq *srq;
	struct wire_port local;
	struct ibv_ah_attr ah;
	enum ibv_mtu mtu;
	uint32_t segment_bytes;
	bool seg_pre_qp;
	size_t page_size;
};

enum step {
	FULL_CONNECT, CREATE_QP, INIT_QP, EXCHANGE_QP,
	RTR_QP, RTS_QP, PEER_READY, DESTROY_QP,
	INIT_QP_ATTR, RTR_QP_ATTR, RTS_QP_ATTR,
	ALLOC_SEG_BUFFER, INIT_SEG_BUFFER, REGISTER_MR, SYNC_REGISTER_SEG, EXCHANGE_SEGMENTS,
	DEREGISTER_MR, FREE_SEG_BUFFER, STEP_COUNT
};

struct timing {
	uint64_t total;
	uint64_t sum;
	uint64_t min;
	uint64_t max;
	unsigned int samples;
	uint64_t *raw_ns;
};

static const char *const step_names[STEP_COUNT] = {
	"full connect", "create qp", "init qp", "exchange qp",
	"rtr qp", "rts qp", "peer ready", "destroy qp",
	"init qp attr", "rtr qp attr", "rts qp attr",
	"alloc seg buffer", "init seg buffer", "register mr", "sync register seg",
	"exchange segments",
	"deregister mr", "free seg buffer",
};

static const char *const trace_names[STEP_COUNT] = {
	"full_connect", "create_qp", "init_qp", "exchange_qp", "rtr_qp",
	"rts_qp", "peer_ready", "destroy_qp", "init_qp_attr", "rtr_qp_attr", "rts_qp_attr",
	"alloc_seg_buffer", "init_seg_buffer", "register_mr", "sync_register_seg",
	"exchange_segments",
	"deregister_mr", "free_seg_buffer",
};

static bool empty_gid(const uint8_t *gid)
{
	static const uint8_t zero[16];

	return memcmp(gid, zero, sizeof(zero)) == 0;
}

static int set_socket_timeout(int fd, int seconds)
{
	struct timeval timeout = { .tv_sec = seconds };

	return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
	       setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

static int open_control(const char *host, const char *bind_addr,
			const char *service, int seconds)
{
	struct addrinfo hints = {
		.ai_socktype = SOCK_STREAM,
		.ai_flags = AI_NUMERICSERV,
	}, *addresses, *addr;
	int fd = -1, one = 1, saved_errno = EADDRNOTAVAIL, ret;

	ret = getaddrinfo(host ? host : bind_addr, service, &hints, &addresses);
	if (ret) {
		fprintf(stderr, "TCP address: %s\n", gai_strerror(ret));
		return -1;
	}

	for (addr = addresses; addr; addr = addr->ai_next) {
		fd = socket(addr->ai_family, SOCK_STREAM | SOCK_CLOEXEC,
			    addr->ai_protocol);
		if (fd < 0) {
			saved_errno = errno;
			continue;
		}
		if (!set_socket_timeout(fd, seconds)) {
			if (host) {
				if (!connect(fd, addr->ai_addr, addr->ai_addrlen))
					break;
			} else if (!setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
					       &one, sizeof(one)) &&
				   !bind(fd, addr->ai_addr, addr->ai_addrlen) &&
				   !listen(fd, 1)) {
				break;
			}
		}
		saved_errno = errno;
		close(fd);
		fd = -1;
	}
	freeaddrinfo(addresses);
	if (fd < 0) {
		errno = saved_errno == EINPROGRESS ? ETIMEDOUT : saved_errno;
		perror(host ? "TCP connect" : "TCP listen");
		return -1;
	}

	if (!host) {
		int client;

		printf("Listening on TCP %s port %s\n", bind_addr, service);
		fflush(stdout);
		do {
			client = accept4(fd, NULL, NULL, SOCK_CLOEXEC);
		} while (client < 0 && errno == EINTR);
		saved_errno = errno;
		close(fd);
		fd = client;
		if (fd < 0) {
			errno = saved_errno;
			perror("TCP accept");
			return -1;
		}
	}

	if (set_socket_timeout(fd, seconds) ||
	    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one))) {
		perror("TCP socket options");
		close(fd);
		return -1;
	}
	return fd;
}

static int send_all(int fd, const void *data, size_t size)
{
	const char *buf = data;
	ssize_t n;

	while (size) {
		n = send(fd, buf, size, MSG_NOSIGNAL);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (!n)
				errno = EPIPE;
			return -1;
		}
		buf += n;
		size -= n;
	}
	return 0;
}

static int recv_all(int fd, void *data, size_t size)
{
	char *buf = data;
	ssize_t n;

	while (size) {
		n = recv(fd, buf, size, 0);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0) {
			if (!n)
				errno = ECONNRESET;
			return -1;
		}
		buf += n;
		size -= n;
	}
	return 0;
}

static int exchange(int fd, bool client, const void *local, void *peer,
		    size_t size)
{
	/* Opposite I/O order also works when a batch exceeds the TCP buffers. */
	if (client) {
		if (send_all(fd, local, size) || recv_all(fd, peer, size))
			return -1;
	} else if (recv_all(fd, peer, size) || send_all(fd, local, size)) {
		return -1;
	}
	return 0;
}

static int open_endpoint(struct endpoint *ep, const char *device, int port,
			 int gid_index, unsigned int count, bool shared_receive)
{
	struct ibv_device **devices, **entry;
	struct ibv_device_attr device_attr;
	struct ibv_gid_entry gid;
	struct ibv_port_attr attr;
	enum addressing addressing = IB_LID;
	int ret;

	devices = ibv_get_device_list(NULL);
	if (!devices) {
		perror("ibv_get_device_list");
		return -1;
	}
	for (entry = devices; *entry; entry++)
		if (!strcmp(ibv_get_device_name(*entry), device))
			break;
	if (!*entry) {
		fprintf(stderr, "RDMA device %s not found\n", device);
		ibv_free_device_list(devices);
		return -1;
	}
	ep->context = ibv_open_device(*entry);
	ibv_free_device_list(devices);
	if (!ep->context) {
		perror("ibv_open_device");
		return -1;
	}

	ret = ibv_query_device(ep->context, &device_attr);
	if (ret) {
		fprintf(stderr, "ibv_query_device: %s\n", strerror(ret));
		return -1;
	}
	if (device_attr.max_qp <= 0 || count > (unsigned int)device_attr.max_qp) {
		fprintf(stderr, "%s supports up to %d QPs (requested %u)\n",
			device, device_attr.max_qp, count);
		return -1;
	}

	ret = ibv_query_port(ep->context, port, &attr);
	if (ret) {
		fprintf(stderr, "ibv_query_port %d: %s\n", port, strerror(ret));
		return -1;
	}
	if (attr.state != IBV_PORT_ACTIVE) {
		fprintf(stderr, "%s port %d is not active\n", device, port);
		return -1;
	}

	switch (attr.link_layer) {
	case IBV_LINK_LAYER_INFINIBAND:
		if (!attr.lid || attr.lid >= 0xc000) {
			fprintf(stderr, "%s port %d has no unicast LID\n",
				device, port);
			return -1;
		}
		if (gid_index >= 0)
			addressing = IB_GLOBAL;
		break;
	case IBV_LINK_LAYER_ETHERNET:
		/* The queried GID will select the RoCE version. */
		break;
	default:
		fprintf(stderr, "Unsupported RDMA link layer %u\n",
			attr.link_layer);
		return -1;
	}
	if (gid_index < 0 && (attr.link_layer == IBV_LINK_LAYER_ETHERNET ||
			      (attr.flags & IBV_QPF_GRH_REQUIRED))) {
		fprintf(stderr, "%s port %d requires a GID index (-g)\n",
			device, port);
		return -1;
	}

	if (gid_index >= 0) {
		ret = ibv_query_gid_ex(ep->context, port, gid_index, &gid, 0);
		if (ret || empty_gid(gid.gid.raw)) {
			fprintf(stderr, "Cannot use GID index %d on %s port %d\n",
				gid_index, device, port);
			return -1;
		}
		if (attr.link_layer == IBV_LINK_LAYER_ETHERNET) {
			if (gid.gid_type == IBV_GID_TYPE_ROCE_V1)
				addressing = ROCE_V1;
			else if (gid.gid_type == IBV_GID_TYPE_ROCE_V2)
				addressing = ROCE_V2;
			else {
				fprintf(stderr, "GID index %d is not a RoCE GID\n",
					gid_index);
				return -1;
			}
		}
		memcpy(ep->local.gid, gid.gid.raw, sizeof(ep->local.gid));
		ep->ah.is_global = 1;
		ep->ah.grh.sgid_index = gid_index;
		ep->ah.grh.hop_limit = 64;
	}

	ep->ah.port_num = port;
	ep->local.magic = htonl(!ep->segment_bytes ? PROTOCOL_MAGIC :
		(ep->seg_pre_qp ? SEGMENT_PROTOCOL_MAGIC : SHARED_SEGMENT_PROTOCOL_MAGIC));
	ep->local.count = htonl(count);
	ep->local.addressing = htonl(addressing);
	ep->local.mtu = htonl(attr.active_mtu);
	ep->local.lid = htonl(attr.lid);
	ep->pd = ibv_alloc_pd(ep->context);
	if (!ep->pd) {
		perror("ibv_alloc_pd");
		return -1;
	}
	ep->cq = ibv_create_cq(ep->context, shared_receive ? 2 : 1, NULL, NULL, 0);
	if (!ep->cq) {
		perror("ibv_create_cq");
		return -1;
	}
	if (shared_receive) {
		struct ibv_srq_init_attr srq_attr = {
			.attr = { .max_wr = 1, .max_sge = 1 },
		};

		ep->srq = ibv_create_srq(ep->pd, &srq_attr);
		if (!ep->srq) {
			perror("ibv_create_srq");
			return -1;
		}
	}
	return 0;
}

static int exchange_ports(int fd, bool client, struct endpoint *ep)
{
	enum addressing addressing = ntohl(ep->local.addressing);
	struct wire_port peer;
	uint32_t mtu, lid;

	if (exchange(fd, client, &ep->local, &peer, sizeof(peer))) {
		perror("Exchange RDMA ports");
		return -1;
	}
	if (peer.magic != ep->local.magic ||
	    peer.count != ep->local.count ||
	    peer.addressing != ep->local.addressing) {
		fprintf(stderr, "Peers must use the same protocol, connection count and addressing mode\n");
		return -1;
	}
	if (ep->segment_bytes) {
		uint32_t size = htonl(ep->segment_bytes), peer_size;

		if (exchange(fd, client, &size, &peer_size, sizeof(size))) {
			perror("Exchange segment size");
			return -1;
		}
		if (peer_size != size) {
			fprintf(stderr, "Peers must use the same --segment-bytes\n");
			return -1;
		}
	}

	mtu = ntohl(peer.mtu);
	lid = ntohl(peer.lid);
	if (mtu < IBV_MTU_256 || mtu > IBV_MTU_4096 ||
	    (addressing <= IB_GLOBAL && (!lid || lid >= 0xc000)) ||
	    (ep->ah.is_global && empty_gid(peer.gid))) {
		fprintf(stderr, "Invalid peer RDMA port information\n");
		return -1;
	}
	ep->mtu = min(mtu, ntohl(ep->local.mtu));
	if (addressing <= IB_GLOBAL)
		ep->ah.dlid = lid;
	memcpy(ep->ah.grh.dgid.raw, peer.gid, sizeof(peer.gid));
	return 0;
}

static void record(struct timing *timing, uint64_t start)
{
	uint64_t elapsed = gettime_ns() - start;

	if (timing->raw_ns)
		timing->raw_ns[timing->samples] = elapsed;
	if (!timing->samples || elapsed < timing->min)
		timing->min = elapsed;
	timing->max = max(timing->max, elapsed);
	timing->sum += elapsed;
	timing->samples++;
}

static int prepare_segments(struct endpoint *ep, struct local_segment *segments,
			    unsigned int count, uint32_t segment_length, struct timing *timing)
{
	uint64_t start, sample;
	unsigned int i;
	int err;

	start = gettime_ns();
	for (i = 0; i < count; i++) {
		sample = gettime_ns();
		err = posix_memalign(&segments[i].buffer, ep->page_size, segment_length);
		record(&timing[ALLOC_SEG_BUFFER], sample);
		if (err) {
			fprintf(stderr, "posix_memalign #%u: %s\n", i + 1, strerror(err));
			return -1;
		}
	}
	timing[ALLOC_SEG_BUFFER].total = gettime_ns() - start;

	start = gettime_ns();
	for (i = 0; i < count; i++) {
		sample = gettime_ns();
		memset(segments[i].buffer, 0, segment_length);
		record(&timing[INIT_SEG_BUFFER], sample);
	}
	timing[INIT_SEG_BUFFER].total = gettime_ns() - start;

	start = gettime_ns();
	for (i = 0; i < count; i++) {
		sample = gettime_ns();
		segments[i].mr = ibv_reg_mr(ep->pd, segments[i].buffer, segment_length,
					  IBV_ACCESS_LOCAL_WRITE | SEGMENT_ACCESS);
		record(&timing[REGISTER_MR], sample);
		if (!segments[i].mr) {
			perror("ibv_reg_mr");
			return -1;
		}
	}
	timing[REGISTER_MR].total = gettime_ns() - start;
	return 0;
}

static int exchange_segments(int fd, bool client, const struct local_segment *segments,
			     struct wire_segment *local, struct wire_segment *peer,
			     unsigned int count, uint32_t segment_bytes, struct timing *timing)
{
	uint64_t start = gettime_ns();
	unsigned int i;

	for (i = 0; i < count; i++) {
		local[i].address = htobe64((uintptr_t)segments[i].buffer);
		local[i].rkey = htonl(segments[i].mr->rkey);
		local[i].length = htonl(segment_bytes);
	}
	if (exchange(fd, client, local, peer, count * sizeof(*local))) {
		perror("Exchange MR descriptors");
		return -1;
	}
	for (i = 0; i < count; i++) {
		if (!peer[i].address || ntohl(peer[i].length) != segment_bytes) {
			fprintf(stderr, "Invalid peer MR descriptor #%u\n", i + 1);
			return -1;
		}
	}
	timing[EXCHANGE_SEGMENTS].total = gettime_ns() - start;
	return 0;
}

static int release_segments(struct local_segment *segments, unsigned int count,
			    struct timing *timing)
{
	uint64_t start = gettime_ns(), sample;
	unsigned int i;
	int err, ret = 0;

	for (i = 0; i < count; i++) {
		if (!segments[i].mr)
			continue;
		sample = gettime_ns();
		err = ibv_dereg_mr(segments[i].mr);
		record(&timing[DEREGISTER_MR], sample);
		if (err) {
			fprintf(stderr, "ibv_dereg_mr #%u: %s\n", i + 1, strerror(err));
			ret = -1;
		} else {
			segments[i].mr = NULL;
		}
	}
	timing[DEREGISTER_MR].total = gettime_ns() - start;

	start = gettime_ns();
	for (i = 0; i < count; i++) {
		if (!segments[i].buffer || segments[i].mr)
			continue;
		sample = gettime_ns();
		free(segments[i].buffer);
		record(&timing[FREE_SEG_BUFFER], sample);
	}
	timing[FREE_SEG_BUFFER].total = gettime_ns() - start;
	return ret;
}

static int modify_qps(struct ibv_qp **qps, unsigned int count,
		      const struct wire_qp *dest, struct ibv_qp_attr *attr,
		      int mask, struct timing *timing, enum step step)
{
	uint64_t start = gettime_ns(), sample;
	unsigned int i;
	enum step attr_step = step == INIT_QP ? INIT_QP_ATTR :
			      (step == RTR_QP ? RTR_QP_ATTR : RTS_QP_ATTR);
	int ret;

	for (i = 0; i < count; i++) {
		sample = gettime_ns();
		struct ibv_qp_attr prepared = *attr;
		if (step == RTR_QP) {
			prepared.dest_qp_num = ntohl(dest[i].qpn);
			prepared.rq_psn = ntohl(dest[i].psn);
		} else if (step == RTS_QP) {
			prepared.sq_psn = ntohl(dest[i].psn);
		}
		record(&timing[attr_step], sample);
		sample = gettime_ns();
		ret = ibv_modify_qp(qps[i], &prepared, mask);
		record(&timing[step], sample);
		if (ret) {
			fprintf(stderr, "%s #%u: %s\n", step_names[step],
				i + 1, strerror(ret));
			return -1;
		}
	}
	timing[step].total = gettime_ns() - start;
	return 0;
}

static int run_batch(int fd, bool client, struct endpoint *ep, unsigned int count,
		     struct timing *timing)
{
	const struct ibv_qp_init_attr qp_init = {
		.send_cq = ep->cq,
		.recv_cq = ep->cq,
		.srq = ep->srq,
		.cap = { .max_send_wr = 1, .max_recv_wr = 1,
			 .max_send_sge = 1, .max_recv_sge = 1 },
		.qp_type = IBV_QPT_RC,
		.sq_sig_all = 1,
	};
	struct ibv_qp_attr init = {
		.qp_state = IBV_QPS_INIT,
		.port_num = ep->ah.port_num,
		.qp_access_flags = ep->segment_bytes ? SEGMENT_ACCESS : 0,
	};
	struct ibv_qp_attr rtr = {
		.qp_state = IBV_QPS_RTR,
		.ah_attr = ep->ah,
		.path_mtu = ep->mtu,
		.max_dest_rd_atomic = 1,
		.min_rnr_timer = 12,
	};
	struct ibv_qp_attr rts = {
		.qp_state = IBV_QPS_RTS,
		.timeout = 14,
		.retry_cnt = 7,
		.rnr_retry = 7,
		.max_rd_atomic = 1,
	};
	struct ibv_qp **qps;
	struct wire_qp *local, *peer;
	struct local_segment *segments = NULL;
	struct wire_segment *local_segments = NULL, *peer_segments = NULL;
	unsigned int i, created = 0;
	unsigned int segment_count = ep->segment_bytes && count ? (ep->seg_pre_qp ? count : 1) : 0;
	uint32_t segment_length = ep->segment_bytes;
	uint64_t full_start, start, sample;
	uint8_t ready = 1, peer_ready;
	int ret = -1, err;

	if (segment_count && !ep->seg_pre_qp) {
		if (count > UINT32_MAX / ep->segment_bytes) {
			fprintf(stderr, "Shared MR length exceeds wire format limit\n");
			return -1;
		}
		segment_length *= count;
	}
	/* Allocate one entry for an empty batch to keep calloc(0) portable. */
	qps = calloc(count ? count : 1, sizeof(*qps));
	local = calloc(count ? count : 1, sizeof(*local));
	peer = calloc(count ? count : 1, sizeof(*peer));
	if (!qps || !local || !peer) {
		perror("Allocate QP batch");
		goto out;
	}
	if (ep->segment_bytes && count) {
		segments = calloc(segment_count, sizeof(*segments));
		local_segments = calloc(segment_count, sizeof(*local_segments));
		peer_segments = calloc(segment_count, sizeof(*peer_segments));
		if (!segments || !local_segments || !peer_segments) {
			perror("Allocate MR batch descriptors");
			goto out;
		}
	}
	for (i = 0; i < count; i++)
		local[i].psn = htonl(get_random() & QP_FIELD_MAX);

	/* Both peers finish batch preparation before starting the timer. */
	if (exchange(fd, client, &ready, &peer_ready, sizeof(ready))) {
		perror("Synchronize QP batch");
		goto out;
	}
	if (peer_ready != ready) {
		fprintf(stderr, "Unexpected QP batch status\n");
		goto out;
	}

	full_start = start = gettime_ns();
	for (i = 0; i < count; i++) {
		struct ibv_qp_init_attr attr = qp_init;

		sample = gettime_ns();
		qps[i] = ibv_create_qp(ep->pd, &attr);
		record(&timing[CREATE_QP], sample);
		if (!qps[i]) {
			perror("ibv_create_qp");
			goto out;
		}
		created++;
		local[i].qpn = htonl(qps[i]->qp_num);
	}
	timing[CREATE_QP].total = gettime_ns() - start;

	if (segments) {
		if (prepare_segments(ep, segments, segment_count, segment_length, timing))
			goto out;
		start = gettime_ns();
		if (exchange(fd, client, &ready, &peer_ready, sizeof(ready))) {
			perror("Synchronize MR registration");
			goto out;
		}
		if (peer_ready != ready) {
			fprintf(stderr, "Unexpected MR registration status\n");
			goto out;
		}
		timing[SYNC_REGISTER_SEG].total = gettime_ns() - start;
		if (exchange_segments(fd, client, segments, local_segments, peer_segments,
				      segment_count, segment_length, timing))
			goto out;
	}

	if (modify_qps(qps, count, NULL, &init, IBV_QP_STATE |
		       IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS,
		       timing, INIT_QP))
		goto out;

	start = gettime_ns();
	if (exchange(fd, client, local, peer, count * sizeof(*local))) {
		perror("Exchange QP endpoints");
		goto out;
	}
	for (i = 0; i < count; i++) {
		if (!peer[i].qpn || ntohl(peer[i].qpn) > QP_FIELD_MAX ||
		    ntohl(peer[i].psn) > QP_FIELD_MAX) {
			fprintf(stderr, "Invalid peer QP endpoint #%u\n", i + 1);
			goto out;
		}
	}
	timing[EXCHANGE_QP].total = gettime_ns() - start;

	if (modify_qps(qps, count, peer, &rtr, IBV_QP_STATE | IBV_QP_AV |
		       IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
		       IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER,
		       timing, RTR_QP) ||
	    modify_qps(qps, count, local, &rts, IBV_QP_STATE | IBV_QP_TIMEOUT |
		       IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY | IBV_QP_SQ_PSN |
		       IBV_QP_MAX_QP_RD_ATOMIC, timing, RTS_QP))
		goto out;

	start = gettime_ns();
	if (exchange(fd, client, &ready, &peer_ready, sizeof(ready))) {
		perror("Exchange QP ready status");
		goto out;
	}
	if (peer_ready != ready) {
		fprintf(stderr, "Unexpected QP ready status\n");
		goto out;
	}
	sample = gettime_ns();
	timing[FULL_CONNECT].total = sample - full_start;
	timing[PEER_READY].total = sample - start;
	ret = 0;

out:
	if (ret)
		shutdown(fd, SHUT_RDWR);
	start = gettime_ns();
	for (i = 0; i < created; i++) {
		sample = gettime_ns();
		err = ibv_destroy_qp(qps[i]);
		record(&timing[DESTROY_QP], sample);
		if (err) {
			fprintf(stderr, "ibv_destroy_qp #%u: %s\n", i + 1,
				strerror(err));
			ret = -1;
		}
	}
	timing[DESTROY_QP].total = gettime_ns() - start;
	if (segments && release_segments(segments, segment_count, timing))
		ret = -1;
	free(peer_segments);
	free(local_segments);
	free(segments);
	free(peer);
	free(local);
	free(qps);
	/* Complete warmup teardown on both peers before the measured batch. */
	if (!ret) {
		if (exchange(fd, client, &ready, &peer_ready, sizeof(ready))) {
			perror("Synchronize QP teardown");
			ret = -1;
		} else if (peer_ready != ready) {
			fprintf(stderr, "Unexpected QP teardown status\n");
			ret = -1;
		}
	}
	return ret;
}

static void show_results(bool client, unsigned int count, bool shared_receive,
			 uint32_t segment_bytes, bool seg_pre_qp, struct timing *timing)
{
	int i;

	printf("%s TCP-coordinated RC QP results:\n", client ? "Client" : "Server");
	printf("qp_conn        %10u\n", count);
	printf("step             avg/conn  total(us)    us/conn    sum(us)    max(us)    min(us)\n");
	for (i = 0; i < STEP_COUNT; i++) {
		struct timing *t = &timing[i];

		if (i >= INIT_QP_ATTR && (i < ALLOC_SEG_BUFFER || !segment_bytes))
			continue;
		printf("%-13s  %10" PRIu64 " %10" PRIu64 " %10" PRIu64
		       " %10" PRIu64 " %10" PRIu64 " %10" PRIu64 "\n",
		       step_names[i], count ? t->total / count / 1000 : 0, t->total / 1000,
		       t->samples ? t->sum / t->samples / 1000 : 0, t->sum / 1000,
		       t->max / 1000, t->min / 1000);
	}
	printf("timing_begin version=1 stack=rdma mode=tcp role=%s group=qp_conn connections=%u"
	       " tp_aware=0 segment_bytes=%" PRIu32 " shared_receive=%u threads=1"
	       " seg_pre_jetty=%u token_id_mode=none\n",
	       client ? "client" : "server", count, segment_bytes, shared_receive, segment_bytes && seg_pre_qp);
	printf("timing_method sample_mean=sum_of_samples/sample_count batch_amortized=batch_wall/connections\n");
	printf("resource_config values=requested transport=rc send_depth=1 receive_depth=1 cq_depth=%u max_sge=1 inline_bytes=0 sq_sig_all=1 retry_count=7 rnr_retry=7 qp_timeout=14 warmup_connections=%u\n",
	       shared_receive ? 2 : 1, count ? 1 : 0);
	printf("segment_plan segments=%u bytes_per_segment=%" PRIu64 " token_allocations=0 token_api=none\n",
	       segment_bytes && count ? (seg_pre_qp ? count : 1) : 0,
	       (uint64_t)segment_bytes * (seg_pre_qp ? 1 : count));
	for (i = 0; i < STEP_COUNT; i++) {
		struct timing *t = &timing[i];
		for (unsigned int j = 0; t->raw_ns && j < t->samples; j++) {
			if (j % 128 == 0)
				printf("stage_samples_ns %s", trace_names[i]);
			printf(" %" PRIu64, t->raw_ns[j]);
			if ((j + 1) % 128 == 0 || j + 1 == t->samples)
				putchar('\n');
		}
	}
	printf("stage_batch_ns full_connect %" PRIu64 "\n", timing[FULL_CONNECT].total);
	printf("stage_batch_ns batch_ready %" PRIu64 "\n", timing[FULL_CONNECT].total);
	printf("stage_batch_ns exchange_qp %" PRIu64 "\n", timing[EXCHANGE_QP].total);
	printf("stage_batch_ns peer_ready %" PRIu64 "\n", timing[PEER_READY].total);
	if (segment_bytes) {
		printf("stage_batch_ns sync_register_seg %" PRIu64 "\n",
		       timing[SYNC_REGISTER_SEG].total);
		printf("stage_batch_ns exchange_segments %" PRIu64 "\n",
		       timing[EXCHANGE_SEGMENTS].total);
	}
	printf("timing_end status=ok\n");
}

static long long option_number(const char *value, long long min_value, long long max_value)
{
	char *end;
	long long n;

	errno = 0;
	n = strtoll(value, &end, 10);
	if (errno || end == value || *end || n < min_value || n > max_value)
		return -1;
	return n;
}

static void usage(FILE *stream, const char *program)
{
	fprintf(stream,
		"Usage: %s -d DEVICE [-i IB_PORT] [-g GID_INDEX] [-c CONNECTIONS]\n"
		"       [-R] [-p TCP_PORT] [-t TIMEOUT_SECONDS] [-b BIND_ADDRESS | SERVER]\n"
		"       [--segment-bytes BYTES] [--seg-pre-qp]\n"
		"       Omit SERVER to listen (default bind address 0.0.0.0).\n"
		"       Defaults: RDMA port 1, 100 connections, TCP port 7471, timeout 30s.\n"
		"       -R uses one shared receive queue for all local QPs.\n"
		"       --segment-bytes registers one shared MR of BYTES * CONNECTIONS (default 0).\n"
		"       --seg-pre-qp registers one MR of BYTES per QP (legacy layout).\n"
		"       Zero connections runs an empty batch without QP warmup.\n"
		"       RoCE requires -g with a local GID index.\n", program);
}

int main(int argc, char **argv)
{
	enum { OPT_SEGMENT_BYTES = 256, OPT_SEG_PRE_QP };
	static const struct option options[] = {
		{ "segment-bytes", required_argument, NULL, OPT_SEGMENT_BYTES },
		{ "seg-pre-qp", no_argument, NULL, OPT_SEG_PRE_QP },
		{}
	};
	struct timing warmup[STEP_COUNT] = {}, timing[STEP_COUNT] = {};
	uint64_t *raw_samples = NULL;
	const char *device = NULL, *service = "7471", *host, *bind_addr = NULL;
	struct endpoint ep = {};
	bool shared_receive = false;
	int port = 1, gid_index = -1, count = 100, seconds = 30;
	int fd = -1, op, err, status = EXIT_FAILURE;
	long long segment_bytes;

	while ((op = getopt_long(argc, argv, "b:c:d:g:hi:p:Rt:", options, NULL)) != -1) {
		switch (op) {
		case 'b':
			bind_addr = optarg;
			break;
		case 'c':
			count = option_number(optarg, 0, INT_MAX);
			if (count < 0)
				goto invalid;
			break;
		case 'd':
			device = optarg;
			break;
		case 'g':
			gid_index = option_number(optarg, 0, UINT8_MAX);
			if (gid_index < 0)
				goto invalid;
			break;
		case 'h':
			usage(stdout, argv[0]);
			return EXIT_SUCCESS;
		case 'i':
			port = option_number(optarg, 1, UINT8_MAX);
			if (port < 0)
				goto invalid;
			break;
		case 'p':
			if (option_number(optarg, 1, UINT16_MAX) < 0)
				goto invalid;
			service = optarg;
			break;
		case 'R':
			shared_receive = true;
			break;
		case 't':
			seconds = option_number(optarg, 1, INT_MAX);
			if (seconds < 0)
				goto invalid;
			break;
		case OPT_SEGMENT_BYTES:
			segment_bytes = option_number(optarg, 0, UINT32_MAX);
			if (segment_bytes < 0)
				goto invalid;
			ep.segment_bytes = segment_bytes;
			break;
		case OPT_SEG_PRE_QP:
			ep.seg_pre_qp = true;
			break;
		default:
			goto invalid;
		}
	}
	if (!device || argc - optind > 1 || (bind_addr && optind < argc))
		goto invalid;
	if (ep.seg_pre_qp && !ep.segment_bytes)
		goto invalid;
	if (ep.segment_bytes && !ep.seg_pre_qp && (uint32_t)count > UINT32_MAX / ep.segment_bytes) {
		fprintf(stderr, "Shared MR length exceeds wire format limit\n");
		goto invalid;
	}
	if (ep.segment_bytes) {
		long page_size = sysconf(_SC_PAGESIZE);

		if (page_size <= 0) {
			fprintf(stderr, "Unable to determine page size\n");
			goto out;
		}
		ep.page_size = page_size;
	}
	host = optind < argc ? argv[optind] : NULL;
	if (open_endpoint(&ep, device, port, gid_index, count, shared_receive))
		goto out;
	fd = open_control(host, bind_addr ? bind_addr : "0.0.0.0", service,
			  seconds);
	if (fd < 0 || exchange_ports(fd, !!host, &ep))
		goto out;
	if (count && run_batch(fd, !!host, &ep, 1, warmup))
		goto out;
	raw_samples = calloc((size_t)STEP_COUNT * (count ? count : 1), sizeof(*raw_samples));
	if (!raw_samples) {
		perror("Allocate timing samples");
		goto out;
	}
	for (int i = 0; i < STEP_COUNT; i++)
		timing[i].raw_ns = raw_samples + (size_t)i * count;
	if (run_batch(fd, !!host, &ep, count, timing))
		goto out;
	if (ep.srq)
		printf("receive_queue     shared\n");
	show_results(!!host, count, shared_receive, ep.segment_bytes, ep.seg_pre_qp, timing);
	status = EXIT_SUCCESS;

out:
	free(raw_samples);
	if (fd >= 0)
		close(fd);
	if (ep.srq) {
		err = ibv_destroy_srq(ep.srq);
		if (err) {
			fprintf(stderr, "ibv_destroy_srq: %s\n", strerror(err));
			status = EXIT_FAILURE;
		}
	}
	if (ep.cq)
		ibv_destroy_cq(ep.cq);
	if (ep.pd)
		ibv_dealloc_pd(ep.pd);
	if (ep.context)
		ibv_close_device(ep.context);
	return status;

invalid:
	usage(stderr, argv[0]);
	return EXIT_FAILURE;
}
