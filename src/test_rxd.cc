#include "application_registry_client.h"
#include "flow_steer_ntuple.h"
#include "rx_rule_client.h"
#include "absl/status/status.h"
#include <arpa/inet.h>
#include <cstdio>
#include <string>
#include <error.h>
#include <poll.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/time.h>

#include <linux/memfd.h>
#include <linux/dma-buf.h>
#include <linux/errqueue.h>
#include <linux/udmabuf.h>
#include <linux/types.h>
#include <linux/netlink.h>
#include <linux/genetlink.h>
#include <linux/netdev.h>
#include <linux/ethtool_netlink.h>
#include <time.h>
#include <net/if.h>

#define MSG_SOCK_DEVMEM 0x2000000
#define PAGE_SHIFT 12

struct dmabuf_cmsg {
        __u64 frag_offset;      /* offset into the dmabuf where the frag starts.
                                 */
        __u32 frag_size;        /* size of the frag. */
        __u32 frag_token;       /* token representing this frag for
                                 * DEVMEM_DONTNEED.
                                 */
        __u32  dmabuf_id;       /* dmabuf id this frag belongs to. */
        __u32 flags;            /* Currently unused. Reserved for future
                                 * uses.
                                 */
};

struct dmabuf_token {
    __u32 token_start;
    __u32 token_count;
};

static int parse_address(const char *str, int port, struct sockaddr_in6 *sin6)
{
	int ret;

	sin6->sin6_family = AF_INET6;
	sin6->sin6_port = htons(port);

	ret = inet_pton(sin6->sin6_family, str, &sin6->sin6_addr);
	if (ret != 1) {
		/* fallback to plain IPv4 */
		ret = inet_pton(AF_INET, str, &sin6->sin6_addr.s6_addr32[3]);
		if (ret != 1)
			return -1;

		/* add ::ffff prefix */
		sin6->sin6_addr.s6_addr32[0] = 0;
		sin6->sin6_addr.s6_addr32[1] = 0;
		sin6->sin6_addr.s6_addr16[4] = 0;
		sin6->sin6_addr.s6_addr16[5] = 0xffff;
	}

	return 0;
}

void do_ncdevmem_test() {
#define TEST_PREFIX "ncdevmem_test"
    const char *server_ip = "192.168.1.209";
	char ctrl_data[sizeof(int) * 20000];
	struct netdev_queue_id *queues;
	size_t non_page_aligned_frags = 0;
	struct sockaddr_in6 client_addr;
	struct sockaddr_in6 server_sin;
	size_t page_aligned_frags = 0;
	size_t total_received = 0;
	socklen_t client_addr_len;
	bool is_devmem = false;
	char *tmp_mem = NULL;
	struct ynl_sock *ys;
	char iobuf[819200];
	char buffer[256];
	int socket_fd;
	int client_fd;
	size_t i = 0;
	int ret;

    parse_address(server_ip, 5201, &server_sin);

    socket_fd = socket(AF_INET6, SOCK_STREAM, 0);
	if (socket_fd < 0)
		error(1, errno, "%s: [FAIL, create socket]\n",TEST_PREFIX);

	fprintf(stderr, "binding to address %s:%d\n", server_ip,
		ntohs(server_sin.sin6_port));

	ret = bind(socket_fd, (struct sockaddr *)&server_sin, sizeof(server_sin));
	if (ret)
		error(1, errno, "%s: [FAIL, bind]\n", TEST_PREFIX);

	ret = listen(socket_fd, 1);
	if (ret)
		error(1, errno, "%s: [FAIL, listen]\n", TEST_PREFIX);

	client_addr_len = sizeof(client_addr);

	inet_ntop(AF_INET6, &server_sin.sin6_addr, buffer,
		  sizeof(buffer));
	fprintf(stderr, "Waiting or connection on %s:%d\n", buffer,
		ntohs(server_sin.sin6_port));
	client_fd = accept(socket_fd, (struct sockaddr *)&client_addr, &client_addr_len);

	inet_ntop(AF_INET6, &client_addr.sin6_addr, buffer,
		  sizeof(buffer));
	fprintf(stderr, "Got connection from %s:%d\n", buffer,
		ntohs(client_addr.sin6_port));

	while (1) {
		struct iovec iov = { .iov_base = iobuf,
				     .iov_len = sizeof(iobuf) };
		struct dmabuf_cmsg *dmabuf_cmsg = NULL;
		struct cmsghdr *cm = NULL;
		struct msghdr msg = { 0 };
		struct dmabuf_token token;
		ssize_t ret;

		is_devmem = false;

		msg.msg_iov = &iov;
		msg.msg_iovlen = 1;
		msg.msg_control = ctrl_data;
		msg.msg_controllen = sizeof(ctrl_data);
		ret = recvmsg(client_fd, &msg, MSG_SOCK_DEVMEM);
		fprintf(stderr, "recvmsg ret=%ld\n", ret);
		if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
			continue;
		if (ret < 0) {
			perror("recvmsg");
			continue;
		}
		if (ret == 0) {
			fprintf(stderr, "client exited\n");
            return;
		}

		i++;
		for (cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
			if (cm->cmsg_level != SOL_SOCKET ||
			    (cm->cmsg_type != SCM_DEVMEM_DMABUF &&
			     cm->cmsg_type != SCM_DEVMEM_LINEAR)) {
				fprintf(stderr, "skipping non-devmem cmsg\n");
				continue;
			}

			dmabuf_cmsg = (struct dmabuf_cmsg *)CMSG_DATA(cm);
			is_devmem = true;

			if (cm->cmsg_type == SCM_DEVMEM_LINEAR) {
				/* TODO: process data copied from skb's linear
				 * buffer.
				 */
				fprintf(stderr,
					"SCM_DEVMEM_LINEAR. dmabuf_cmsg->frag_size=%u\n",
					dmabuf_cmsg->frag_size);

				continue;
			}

			token.token_start = dmabuf_cmsg->frag_token;
			token.token_count = 1;

			total_received += dmabuf_cmsg->frag_size;
			fprintf(stderr,
				"received frag_page=%llu, in_page_offset=%llu, frag_offset=%llu, frag_size=%u, token=%u, total_received=%lu, dmabuf_id=%u\n",
				dmabuf_cmsg->frag_offset >> PAGE_SHIFT,
				dmabuf_cmsg->frag_offset % getpagesize(),
				dmabuf_cmsg->frag_offset,
				dmabuf_cmsg->frag_size, dmabuf_cmsg->frag_token,
				total_received, dmabuf_cmsg->dmabuf_id);

			if (dmabuf_cmsg->frag_size % getpagesize())
				non_page_aligned_frags++;
			else
				page_aligned_frags++;

			ret = setsockopt(client_fd, SOL_SOCKET,
					 SO_DEVMEM_DONTNEED, &token,
					 sizeof(token));
			if (ret != 1)
				error(1, 0,
				      "SO_DEVMEM_DONTNEED not enough tokens");
		}
		if (!is_devmem)
			error(1, 0, "flow steering error\n");

		fprintf(stderr, "total_received=%lu\n", total_received);
	}
}

int main() {
    printf("test_rxd start\n");
    //这里的prefix是指rxd的socket文件路径，需要和rxd的socket文件路径一致
    ApplicationRegistryClient client("/run/tcpx");
    absl::Status status = client.Init();
    if (!status.ok()) {
        // 处理初始化错误，例如打印错误信息
        fprintf(stderr, "Init failed:%s\n", status.ToString().c_str());
        return 1; // 或者其他错误码
    }
    printf("ApplicationRegistryClient init success\n");


    RxRuleClient rx_rule_client("/run/tcpx");
    FlowSteerRuleOp op = FlowSteerRuleOp::CREATE;

    FlowSteerNtuple flow_steer_ntuple;
    flow_steer_ntuple.flow_type = 1;
    flow_steer_ntuple.src_sin.sin_family = AF_INET;
    flow_steer_ntuple.src_sin.sin_port = htons(5201);
    flow_steer_ntuple.src_sin.sin_addr.s_addr = inet_addr("192.168.1.210");
    flow_steer_ntuple.dst_sin.sin_family = AF_INET;
    flow_steer_ntuple.dst_sin.sin_port = htons(5201);
    flow_steer_ntuple.dst_sin.sin_addr.s_addr = inet_addr("192.168.1.209");


    std::string gpu_pci_addr = "0000:07:00.0";
    int qid = 0;
    status = rx_rule_client.UpdateFlowSteerRule(op, flow_steer_ntuple,
                                               gpu_pci_addr, qid);
    if (!status.ok()) {
        // 处理更新规则错误
        fprintf(stderr, "UpdateFlowSteerRule failed: %s\n", status.ToString().c_str());
        // 根据需要决定是否在此处返回
    }

    do_ncdevmem_test();

    op = FlowSteerRuleOp::DELETE;
    status = rx_rule_client.UpdateFlowSteerRule(op, flow_steer_ntuple,
                                               gpu_pci_addr, qid);
    if (!status.ok()) {
        // 处理更新规则错误
        fprintf(stderr, "UpdateFlowSteerRule failed: %s\n", status.ToString().c_str());
        // 根据需要决定是否在此处返回
    }

    status = client.Cleanup();
    if (!status.ok()) {
        // 处理清理错误
        fprintf(stderr, "Cleanup failed: %s\n", status.ToString().c_str());
        return 1; // 或者其他错误码
    }
    
    printf("ApplicationRegistryClient cleanup success\n");
    return 0;
}