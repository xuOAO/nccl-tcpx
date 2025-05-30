/*
 Copyright 2024 Google LLC

 Licensed under the Apache License, Version 2.0 (the "License");
 you may not use this file except in compliance with the License.
 You may obtain a copy of the License at

      https://www.apache.org/licenses/LICENSE-2.0

 Unless required by applicable law or agreed to in writing, software
 distributed under the License is distributed on an "AS IS" BASIS,
 WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 See the License for the specific language governing permissions and
 limitations under the License.
 */

#include "tx_pool.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
//TCPXMODIFIED : 我需要一个函数来获取ifindex
#include <dirent.h>
#include <net/if.h>
//TCPXMODIFIED : 我需要头文件支持bind_txq
extern "C"{
  #include "devmemtcp/netdev-user.h"
  #include "devmemtcp/ynl.h"
}

#include "common.h"
#include "debug1.h"
#include "param1.h"

#include "../macro.h"


/**** p2pdma begin ****/

const char cfg_procfs_prefix[] = "/proc/driver/nvdma";

struct page_vec_create_info {
  unsigned long gpu_vaddr;
  unsigned long size;
};

#define PAGE_VEC_CREATE _IOW('c', 'c', struct page_vec_create_info)
#define PAGE_VEC_START_OFF _IOR('c', 'o', int)

int get_gpumem_pages_fd(char pci_addr[16], CUdeviceptr gpu_mem,
                         size_t gpu_mem_sz, int* align_offp) {
  char path[256];
  sprintf(path, "%s/%s/new_fd", cfg_procfs_prefix, pci_addr);

  int ret;
  int fd = open(path, O_WRONLY);
  if (fd == -1) {
    WARN("Error opening %s", path);
    return -EBADF;
  }

  struct page_vec_create_info create_info = {(unsigned long) gpu_mem, gpu_mem_sz};
  ret = ioctl(fd, PAGE_VEC_CREATE, &create_info);
  if (ret < 0) {
    WARN("ioctl() failed: %s", strerror(errno));
    goto err_close;
  }

  if (close(fd)) {
    WARN("close: %s", strerror(errno));
    return -EIO;
  }

  INFO(TCPX_NET, "Registered region 0x%lx of %lu Bytes", gpu_mem, gpu_mem_sz);
  if (ioctl(ret, PAGE_VEC_START_OFF, align_offp)) {
    WARN("Error getting start offset: %s", strerror(errno));
  }
  return ret;

err_close:
  close(fd);
  return -EIO;
}

/**** p2pdma end ****/

/**** dmabuf begin ****/

#include "linux/types.h"

// internal ioctl API structs
const char cfg_nvp2pdmabuf_procfs_prefix[] = "/proc/driver/nvp2p_dma_buf";
struct gpumem_dma_buf_create_info {
  unsigned long gpu_vaddr;
  unsigned long size;
};
#define GPUMEM_DMA_BUF_CREATE _IOW('c', 'c', struct gpumem_dma_buf_create_info)

struct dma_buf_create_pages_info {
  __u64 pci_bdf[3];
  __s32 dma_buf_fd;
  __s32 create_page_pool;
};

#define DMA_BUF_BASE 'b'
#define DMA_BUF_CREATE_PAGES _IOW(DMA_BUF_BASE, 2, struct dma_buf_create_pages_info)
TCPX_PARAM(RegDmabufUseInternalApi, "GPUDIRECTTCPX_REG_DMABUF_USE_INTERNAL_API", 0);

//TCPXMODIFIED : 我需要一个函数来获取ifindex
//TCPXTODO : 后序改成通过环境变量ifname来获取ifindex
static int get_ifindex_from_pci(const char* pci_addr) {
  char path[256];
#define IF_NAMESIZE 16
  char ifname[IF_NAMESIZE];
  DIR *dir;
  struct dirent *entry;
  int ifindex = -1;

  // 构建sysfs路径
  snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/net", pci_addr);
  
  dir = opendir(path);
  if (!dir) {
    WARN("Failed to open directory %s: %s", path, strerror(errno));
    return -1;
  }

  // 读取net目录下的第一个接口名称
  while ((entry = readdir(dir)) != NULL) {
    if (entry->d_name[0] != '.') {
      strncpy(ifname, entry->d_name, IF_NAMESIZE);
      ifindex = if_nametoindex(ifname);
      break;
    }
  }

  closedir(dir);
  return ifindex;
}

//TCPXMODIFIED : 从ncdevmem.c移植过来的bind_tx_queue
static int bind_tx_queue(unsigned int ifindex, unsigned int dmabuf_fd,
                        struct ynl_sock **ys)
{
    struct netdev_bind_tx_req *req = NULL;
    struct netdev_bind_tx_rsp *rsp = NULL;
    struct ynl_error yerr;
    int ret = -1;

    *ys = ynl_sock_create(&ynl_netdev_family, &yerr);
    if (!*ys) {
        WARN("YNL: %s", yerr.msg);
        return -1;
    }

    req = netdev_bind_tx_req_alloc();
    netdev_bind_tx_req_set_ifindex(req, ifindex);
    netdev_bind_tx_req_set_fd(req, dmabuf_fd);

    rsp = netdev_bind_tx(*ys, req);
    if (!rsp) {
        WARN("netdev_bind_tx failed");
        goto err_close;
    }

    if (!rsp->_present.id) {
        WARN("id not present");
        goto err_close;
    }

    printf("got dmabuf id = %d\n", rsp->id);
    ret = rsp->id;

err_close:
    if (ret < 0) {
        WARN("YNL failed: %s", (*ys)->err.msg);
    }
    netdev_bind_tx_req_free(req);
    netdev_bind_tx_rsp_free(rsp);
    if (ret < 0) {
        ynl_sock_destroy(*ys);
        *ys = NULL;
    }
    return ret;
}

//TCPXMODIFIED : 添加，这里添加dmabuf_id
int get_gpumem_dmabuf_pages_fd(char* gpu_pci_addr, char* nic_pci_addr, CUdeviceptr gpu_mem, size_t gpu_mem_sz, int* dma_buf_fd, int* dmabuf_id) {
  int err, ret, fd;
  //TCPXMODIFIED : 我需要一个ys来绑定txq
  struct ynl_sock *ys = NULL;

  if (TCPX_GET_PARAM(RegDmabufUseInternalApi) == 0) {
    CUresult cu_ret;
    cu_ret = cuMemGetHandleForAddressRange((void*)dma_buf_fd, (CUdeviceptr)gpu_mem,
                                  gpu_mem_sz, CU_MEM_RANGE_HANDLE_TYPE_DMA_BUF_FD,
                                  0);

    if (*dma_buf_fd < 0) {
      const char* name, *msg;
      cuGetErrorName(cu_ret, &name);
      cuGetErrorString(cu_ret, &msg);
      WARN("cuMemGetHandleForAddressRange (%p, %zu) failed, %s %s", gpu_mem, gpu_mem_sz, name, msg);
      return -1;
    }
  } else
  {
    char path[256];
    sprintf(path, "%s/%s/new_fd", cfg_nvp2pdmabuf_procfs_prefix, gpu_pci_addr);

    fd = open(path, O_WRONLY);
    if (fd == -1) {
      WARN("Error opening %s", path);
      return -EBADF;
    }

    INFO(TCPX_NET, "create_info = { %p, %zu }", gpu_mem, gpu_mem_sz);
    struct gpumem_dma_buf_create_info create_info = {gpu_mem, gpu_mem_sz};
    ret = ioctl(fd, GPUMEM_DMA_BUF_CREATE, &create_info);
    if (ret < 0) {
      perror("ioctl gpumem dma_buf create");
      err = -EIO;
      goto err_close;
    }

    if (close(fd)) {
      perror("close");
      err = -EIO;
      return err;
    }

    *dma_buf_fd = ret;
  }

  INFO(TCPX_INIT | TCPX_NET,
       "NET/" PRODUCT_NAME ": Registered dmabuf region 0x%lx of %lu Bytes", gpu_mem,
       gpu_mem_sz);
  struct dma_buf_create_pages_info info;
  info.dma_buf_fd = *dma_buf_fd;
  info.create_page_pool = 0;

  uint16_t pci_bdf[3];
  ret = sscanf(nic_pci_addr, "0000:%hx:%hx.%hx",
               &pci_bdf[0], &pci_bdf[1], &pci_bdf[2]);
  info.pci_bdf[0] = pci_bdf[0];
  info.pci_bdf[1] = pci_bdf[1];
  info.pci_bdf[2] = pci_bdf[2];
  if (ret != 3) {
    err = -EINVAL;
    goto err_close_dmabuf;
  }

  //TCPXMODIFIED : 替换成ynl的bind_txq
  // ret = ioctl(*dma_buf_fd, DMA_BUF_CREATE_PAGES, &info);
  ret = bind_tx_queue(get_ifindex_from_pci(nic_pci_addr), *dma_buf_fd, &ys);
  printf("nic_pci_addr %s, ifindex %d, dmabuf_id %d\n", nic_pci_addr, get_ifindex_from_pci(nic_pci_addr), ret);
  if (ret < 0) {
    perror("ioctl get dma_buf frags");
    err = -EIO;
    goto err_close_dmabuf;
  }
  *dmabuf_id = ret;
  return ret;

err_close_dmabuf:
  close(*dma_buf_fd);
  return err;
err_close:
  close(fd);
  return err;
}

/**** dmabuf end ****/