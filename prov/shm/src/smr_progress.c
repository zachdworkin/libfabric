/*
 * Copyright (c) Intel Corporation. All rights reserved
 *
 * This software is available to you under a choice of one of two
 * licenses.  You may choose to be licensed under the terms of the GNU
 * General Public License (GPL) Version 2, available from the file
 * COPYING in the main directory of this source tree, or the
 * BSD license below:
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

#include <poll.h>
#include <sys/stat.h>

#include "smr.h"
#include "smr_dsa.h"
#include "ofi_atomic.h"
#include "ofi_mb.h"

static void smr_progress_overflow(struct smr_ep *ep)
{
	struct smr_region *peer_smr;
	struct smr_cmd *ce, *cmd;
	int64_t pos;
	struct slist_entry *entry;
	int ret;

	entry = ep->overflow_list.head;
	while (entry) {
		cmd = container_of(container_of(entry, struct smr_cmd_hdr,
				   entry), struct smr_cmd, hdr);
		peer_smr = smr_peer_region(ep, cmd->hdr.tx_id);
		ret = smr_cmd_queue_next(smr_cmd_queue(peer_smr), &ce, &pos);
		if (ret == -FI_ENOENT)
			return;

		ce->hdr.smr_flags = cmd->hdr.smr_flags;
		ce->hdr.entry = smr_local_to_peer(ep, peer_smr, cmd->hdr.tx_id,
						  cmd->hdr.rx_id,
						  (uintptr_t) cmd);

		slist_remove_head(&ep->overflow_list);
		smr_cmd_queue_commit(ce, pos);
		entry = ep->overflow_list.head;
	}
}

void smr_try_send_cmd(struct smr_ep *ep, struct smr_cmd *cmd)
{
	cmd->hdr.entry = 0;
	slist_insert_tail((struct slist_entry *) &cmd->hdr.entry,
			  &ep->overflow_list);
	smr_progress_overflow(ep);
}

void smr_free_ifbs(struct smr_ep *ep, struct smr_cmd *cmd,
		       struct smr_pend_entry *pending)
{
	struct smr_region *peer_smr = smr_peer_region(ep, cmd->hdr.tx_id);
	int i;

	for (i = cmd->data.buf_batch_size - 1; i >= 0; i--)
		smr_return_ifb(peer_smr, cmd->data.ifb[i]);
}

static int smr_ipc_copy_tx(struct smr_ep *ep, struct smr_cmd *cmd,
			   struct smr_pend_entry *pend)
{
	struct smr_domain *domain;
	struct ofi_mr_entry *mr_entry;
	enum fi_hmem_iface iface = cmd->data.ipc_info.iface;
	uint64_t device = cmd->data.ipc_info.device;
	ssize_t ret;
	void *ptr;

	domain = container_of(ep->util_ep.domain, struct smr_domain,
			      util_domain);

	if (!domain->ipc_cache) {
		ret = -FI_ENOSYS;
		goto out;
	}

	if (iface == FI_HMEM_ZE)
		ze_set_pid_fd((void **) &cmd->data.ipc_info.ipc_handle,
			      ep->map->peers[cmd->hdr.tx_id].pid_fd);

	ret = ofi_ipc_cache_search(domain->ipc_cache, cmd->hdr.tx_id,
				   &cmd->data.ipc_info, &mr_entry);
	if (ret)
		goto out;

	ptr = (char *) (uintptr_t) mr_entry->info.mapped_addr +
	      (uintptr_t) cmd->data.ipc_info.offset;

	if (cmd->hdr.op == ofi_op_read_req) {
		ret = ofi_copy_to_hmem_iov(iface, device, pend->iov,
					   pend->iov_count, 0, ptr,
					   cmd->hdr.size);
	} else {
		ret = ofi_copy_from_hmem_iov(ptr, cmd->hdr.size, iface, device,
					     pend->iov, pend->iov_count, 0);
	}

	if (ret == cmd->hdr.size)
		ret = FI_SUCCESS;
	else if (ret >= 0)
		ret = -FI_ETRUNC;
	ofi_mr_cache_delete(domain->ipc_cache, mr_entry);
out:
	if (ret) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"IPC copy to receiver failed with code %d\n",
			(int) -ret);
		cmd->hdr.smr_flags |= SMR_OP_ERROR;
	}

	pend->bytes_done = cmd->hdr.size;
	smr_ifm_signal(ep, cmd, SMR_IFM_READY);
	return -FI_EAGAIN;
}

static int smr_progress_return_entry(struct smr_ep *ep, struct smr_cmd *cmd,
				     struct smr_pend_entry *pend)
{
	struct smr_inject_buf *tx_buf = NULL;
	uint8_t *src;
	ssize_t hmem_copy_ret;
	int ret = FI_SUCCESS;

	switch (cmd->hdr.proto) {
	case smr_proto_inline:
		if (cmd->hdr.op != ofi_op_atomic &&
		    !(cmd->hdr.smr_flags & SMR_OP_ERROR)) {
			hmem_copy_ret = ofi_copy_to_mr_iov(pend->mr, pend->iov,
							   pend->iov_count, 0,
							   cmd->data.msg,
							   cmd->hdr.size);
			if (hmem_copy_ret != cmd->hdr.size) {
				cmd->hdr.smr_flags |= SMR_OP_ERROR;
				ret = hmem_copy_ret < 0 ?
				      (int) hmem_copy_ret : -FI_ETRUNC;
			}
		}
		break;
	case smr_proto_iov:
		if ((cmd->hdr.smr_flags & SMR_RX_EXPORT_IPC) &&
		    pend->bytes_done != cmd->hdr.size)
			return smr_ipc_copy_tx(ep, cmd, pend);
		break;
	case smr_proto_ipc:
		assert(pend->mr[0]);
		break;
	case smr_proto_sar:
		if (cmd->hdr.smr_flags & SMR_OP_ERROR) {
			smr_free_ifbs(ep, cmd, pend);
			return -FI_EIO;
		}

		if (cmd->hdr.op == ofi_op_read_req ||
		    cmd->hdr.op == ofi_op_atomic_fetch ||
		    cmd->hdr.op == ofi_op_atomic_compare) {
			ret = pend->sar_copy_fn(ep, pend);
			if (ret == -FI_EBUSY)
				return -FI_EAGAIN;

			if (ret) {
				cmd->hdr.smr_flags |= SMR_OP_ERROR;
				smr_free_ifbs(ep, cmd, pend);
				return -FI_EIO;
			}

			if (pend->bytes_done == cmd->hdr.size) {
				smr_free_ifbs(ep, cmd, pend);
				return FI_SUCCESS;
			}
			smr_ifm_signal(ep, cmd, SMR_IFM_READY);
			return -FI_EAGAIN;
		}

		if (pend->bytes_done == cmd->hdr.size) {
			smr_free_ifbs(ep, cmd, pend);
			return FI_SUCCESS;
		}

		ret = pend->sar_copy_fn(ep, pend);
		if (ret && ret != -FI_EBUSY)
			return ret;

		smr_ifm_signal(ep, cmd, ret ? SMR_IFM_BUSY : SMR_IFM_READY);
		return -FI_EAGAIN;
	case smr_proto_inject:
		assert(pend);
		if (cmd->hdr.op == ofi_op_read_req ||
		    cmd->hdr.op == ofi_op_atomic ||
		    cmd->hdr.op == ofi_op_atomic_fetch ||
		    cmd->hdr.op == ofi_op_atomic_compare) {
			tx_buf = smr_get_ptr(ep->region, cmd->hdr.proto_data);
			if (pend->bytes_done != cmd->hdr.size &&
			    cmd->hdr.op != ofi_op_atomic) {
				src = cmd->hdr.op == ofi_op_atomic_compare ?
					tx_buf->buf : tx_buf->data;
				hmem_copy_ret  = ofi_copy_to_mr_iov(
							pend->mr, pend->iov,
							pend->iov_count,
							0, src, cmd->hdr.size);

				if (hmem_copy_ret < 0) {
					FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
						"RMA read/fetch failed "
						"with code %d\n",
						(int)(-hmem_copy_ret));
					ret = hmem_copy_ret;
				} else if (hmem_copy_ret != cmd->hdr.size) {
					FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
						"Incomplete rma read/fetch "
						"buffer copied\n");
					ret = -FI_ETRUNC;
				}
			}
			smr_return_inject_buf(ep->region, tx_buf);
		}
		break;
	default:
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"unidentified operation type\n");
	}

	return ret;
}

static void smr_progress_return(struct smr_ep *ep)
{
	struct smr_return_entry *queue_entry;
	struct smr_cmd *cmd;
	struct smr_pend_entry *pending;
	int64_t pos;
	int ret;

	while (1) {
		ret = smr_return_queue_head(smr_return_queue(ep->region),
					    &queue_entry, &pos);
		if (ret == -FI_ENOENT)
			break;

		cmd = (struct smr_cmd *) queue_entry->ptr;
		pending = (struct smr_pend_entry *) cmd->hdr.tx_ctx;

		ret = smr_progress_return_entry(ep, cmd, pending);
		if (ret != -FI_EAGAIN) {
			assert(pending);
			if (cmd->hdr.smr_flags & SMR_OP_ERROR) {
				ret = smr_write_err_comp(
						ep->util_ep.tx_cq,
						pending->comp_ctx,
						pending->comp_flags,
						cmd->hdr.tag, -FI_EIO);
			} else {
				ret = smr_complete_tx(
						ep, pending->comp_ctx,
						cmd->hdr.op,
						pending->comp_flags);
			}
			if (ret) {
				FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
					"unable to process "
					"tx completion\n");
			}
			ofi_buf_free(pending);
			smr_freestack_push(smr_cmd_stack(ep->region), cmd);
		}
		smr_return_queue_release(smr_return_queue(ep->region),
					 queue_entry, pos);
	}
}

static ssize_t smr_progress_inline(struct smr_ep *ep, struct smr_cmd *cmd,
				   struct fi_peer_rx_entry *rx_entry,
				   struct ofi_mr **mr, struct iovec *iov,
				   size_t iov_count)
{
	ssize_t ret;

	ret = ofi_copy_to_mr_iov(mr, iov, iov_count, 0, cmd->data.msg,
				 cmd->hdr.size);
	if (ret < 0) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"inline recv failed with code %d\n", (int)(-ret));
		return ret;
	}
	if (ret != cmd->hdr.size) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL, "inline recv truncated\n");
		return -FI_ETRUNC;
	}
	return FI_SUCCESS;
}

static ssize_t smr_progress_inject(struct smr_ep *ep, struct smr_cmd *cmd,
				   struct fi_peer_rx_entry *rx_entry,
				   struct ofi_mr **mr, struct iovec *iov,
				   size_t iov_count)
{
	struct smr_inject_buf *tx_buf;
	ssize_t ret;

	if (cmd->hdr.op != ofi_op_read_req) {
		tx_buf = smr_get_ptr(ep->region, cmd->hdr.proto_data);
		ret = ofi_copy_to_mr_iov(mr, iov, iov_count, 0, tx_buf->data,
					 cmd->hdr.size);
		smr_return_inject_buf(ep->region, tx_buf);
	} else {
		tx_buf = smr_get_ptr(smr_peer_region(ep, cmd->hdr.tx_id),
				     cmd->hdr.proto_data);
		ret = ofi_copy_from_mr_iov(tx_buf->data, cmd->hdr.size, mr,
					   iov, iov_count, 0);
	}

	if (ret < 0) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"inject recv failed with code %lu\n", ret);
		cmd->hdr.smr_flags |= SMR_OP_ERROR;
	} else if (ret != cmd->hdr.size) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"inject recv truncated. Expected size %zu copied size "
			"%zu\n", cmd->hdr.size, ret);
		ret = -FI_ETRUNC;
		cmd->hdr.smr_flags |= SMR_OP_ERROR;
	} else {
		ret = FI_SUCCESS;
	}

	return ret;
}

static void smr_ifm_start(struct smr_ep *ep, struct smr_pend_entry *pend);
static ssize_t smr_progress_iov_hmem(struct smr_ep *ep, struct smr_cmd *cmd,
				     struct fi_peer_rx_entry *rx_entry,
				     struct ofi_mr **mr, struct iovec *iov,
				     size_t iov_count);
static bool smr_rx_all_host(struct ofi_mr **mr, struct iovec *iov,
			    size_t iov_count, size_t size);

static ssize_t smr_progress_iov(struct smr_ep *ep, struct smr_cmd *cmd,
				struct fi_peer_rx_entry *rx_entry,
				struct ofi_mr **mr, struct iovec *iov,
				size_t iov_count)
{
	struct smr_region *peer_smr;
	struct ofi_xpmem_client *xpmem;
	int ret;

	if (!smr_rx_all_host(mr, iov, iov_count, cmd->hdr.size))
		return smr_progress_iov_hmem(ep, cmd, rx_entry, mr, iov,
					     iov_count);

	peer_smr = smr_peer_region(ep, cmd->hdr.rx_id);

	xpmem = &smr_peer_data(ep->region)[cmd->hdr.rx_id].xpmem;

	ret = ofi_shm_p2p_copy(xpmem->avail ? FI_SHM_P2P_XPMEM : FI_SHM_P2P_CMA,
			       iov, iov_count, cmd->data.iov,
			       cmd->data.iov_count, cmd->hdr.size,
			       peer_smr->pid, cmd->hdr.op == ofi_op_read_req,
			       xpmem);
	if (ret)
		cmd->hdr.smr_flags |= SMR_OP_ERROR;

	return ret;
}

static int smr_buffer_sar(struct smr_ep *ep, struct smr_pend_entry *sar_entry,
			  struct smr_cmd_ctx *cmd_ctx)
{
	struct smr_ifb *ifb;
	struct smr_unexp_buf *buf;
	struct smr_cmd *cmd = cmd_ctx->cmd;
	size_t bytes;
	int next_buf = 0;

	if (!sar_entry->bytes_done &&
	    smr_eager_get(sar_entry->cmd) != SMR_IFM_READY)
		return -FI_EAGAIN;

	while (next_buf < cmd->data.buf_batch_size &&
	       sar_entry->bytes_done < cmd->hdr.size) {
		buf = ofi_buf_alloc(ep->unexp_buf_pool);
		if (!buf) {
			FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
				"Error allocating buffer for unexpected SAR "
				"(-FI_ENOMEM)\n");
			return -FI_ENOMEM;
		}
		slist_insert_tail(&buf->entry, &cmd_ctx->buf_list);

		ifb = smr_ifb_addr_at(ep->region, cmd->data.ifb[next_buf]);
		bytes = MIN(cmd->hdr.size - sar_entry->bytes_done,
			    SMR_IFB_SIZE);

		memcpy(buf->buf, ifb->buf, bytes);

		sar_entry->bytes_done += bytes;
		next_buf++;
	}

	if (sar_entry->bytes_done == cmd->hdr.size)
		smr_ifm_finish(ep, sar_entry);
	return FI_SUCCESS;
}

static ssize_t smr_try_copy_rx_sar(struct smr_ep *ep,
				   struct smr_pend_entry *pend)
{
	ssize_t ret;

	ret = pend->sar_copy_fn(ep, pend);
	if (ret) {
		if (ret == -FI_EAGAIN)
			dlist_insert_tail(&pend->entry, &ep->async_cpy_list);
		else if (ret && ret != -FI_EBUSY)
			pend->cmd->hdr.smr_flags |= SMR_OP_ERROR;
	}
	return ret;
}

static int smr_progress_pending_sar(struct smr_ep *ep, struct smr_cmd *cmd)
{
	struct smr_pend_entry *pend;
	int ret;

	pend = (struct smr_pend_entry *) cmd->hdr.rx_ctx;
	if (pend->rx_entry && pend->rx_entry->peer_context) {
		ret = smr_buffer_sar(ep, pend, pend->rx_entry->peer_context);
		if (ret == -FI_EAGAIN) {
			dlist_insert_tail(&pend->entry, &ep->async_cpy_list);
			return FI_SUCCESS;
		}
		if (ret)
			cmd->hdr.smr_flags |= SMR_OP_ERROR;
		goto out;
	}

	ret = smr_try_copy_rx_sar(ep, pend);
	if (ret == -FI_EBUSY || ret == -FI_EAGAIN)
		return FI_SUCCESS;

	if (pend->bytes_done == cmd->hdr.size ||
	    pend->cmd->hdr.smr_flags & SMR_OP_ERROR) {
		if (pend->cmd->hdr.smr_flags & SMR_OP_ERROR) {
			ret = smr_write_err_comp(ep->util_ep.rx_cq,
						 pend->comp_ctx,
						 pend->comp_flags,
						 cmd->hdr.tag, -FI_EIO);
		} else {
			ret = smr_complete_rx(ep, pend->comp_ctx,
					      cmd->hdr.op,
					      pend->comp_flags,
					      pend->bytes_done,
					      pend->iov[0].iov_base,
					      cmd->hdr.rx_id, cmd->hdr.tag,
					      cmd->hdr.cq_data);
		}
		if (ret) {
			FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
				"unable to process rx completion\n");
		}
		if (pend->rx_entry)
			ep->srx->owner_ops->free_entry(pend->rx_entry);

		smr_ifm_finish(ep, pend);
		ofi_buf_free(pend);
	}

out:
	smr_return_cmd(ep, cmd);
	return ret;
}

static int smr_progress_pending_iov(struct smr_ep *ep, struct smr_cmd *cmd)
{
	struct smr_pend_entry *pend;
	int ret;

	pend = (struct smr_pend_entry *) cmd->hdr.rx_ctx;
	if (cmd->hdr.smr_flags & SMR_OP_ERROR) {
		ret = smr_write_err_comp(ep->util_ep.rx_cq, pend->comp_ctx,
					 pend->comp_flags, cmd->hdr.tag,
					 -FI_EIO);
	} else {
		ret = smr_complete_rx(ep, pend->comp_ctx, cmd->hdr.op,
				      pend->comp_flags, cmd->hdr.size,
				      pend->iov[0].iov_base, cmd->hdr.rx_id,
				      cmd->hdr.tag, cmd->hdr.cq_data);
	}
	if (ret) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"unable to process rx completion\n");
	}
	if (pend->rx_entry)
		ep->srx->owner_ops->free_entry(pend->rx_entry);

	smr_ifm_finish(ep, pend);
	ofi_buf_free(pend);
	smr_return_cmd(ep, cmd);
	return ret;
}

static int smr_progress_pending(struct smr_ep *ep, struct smr_cmd *cmd)
{
	switch (cmd->hdr.proto) {
	case smr_proto_iov:
		return smr_progress_pending_iov(ep, cmd);
	case smr_proto_sar:
		return smr_progress_pending_sar(ep, cmd);
	default:
		return -FI_EINVAL;
	}
}

static void smr_init_rx_pend(struct smr_pend_entry *pend, struct smr_cmd *cmd,
			     struct fi_peer_rx_entry *rx_entry,
			     struct ofi_mr **mr, struct iovec *iov,
			     size_t iov_count)
{
	pend->type = SMR_RX_ENTRY;
	if (rx_entry) {
		pend->comp_ctx = rx_entry->context;
		pend->comp_flags = smr_rx_cq_flags(rx_entry->flags,
						   cmd->hdr.smr_flags);
	} else {
		pend->comp_ctx = NULL;
		pend->comp_flags = smr_rx_cq_flags(0, cmd->hdr.smr_flags);
	}

	pend->cmd = cmd;

	pend->sar_dir = pend->cmd->hdr.op == ofi_op_read_req ?
			OFI_COPY_IOV_TO_BUF : OFI_COPY_BUF_TO_IOV;

	pend->bytes_done = 0;
	pend->dsa_busy = false;
	dlist_init(&pend->ifm_entry);
	pend->ifm_peer = cmd->hdr.rx_id;
	if (iov) {
		memcpy(pend->iov, iov, sizeof(*iov) * iov_count);
		pend->iov_count = iov_count;
		if (mr)
			memcpy(pend->mr, mr, sizeof(*mr) * iov_count);
		else
			memset(pend->mr, 0, sizeof(*mr) * iov_count);
	}
	pend->rx_entry = rx_entry;
}

void smr_ifm_finish(struct smr_ep *ep, struct smr_pend_entry *pend)
{
	smr_ifm_unlink(pend);
	smr_ifm_set(ep, pend->ifm_peer, SMR_IFM_FREE);
}

static void smr_ifm_start(struct smr_ep *ep, struct smr_pend_entry *pend)
{
	smr_ifm_link(ep, pend);
	smr_ifm_set(ep, pend->ifm_peer, SMR_IFM_ACTIVE);
}

static bool smr_peer_dead(struct smr_ep *ep, int16_t id)
{
	struct smr_peer *peer = &ep->map->peers[id];
	struct pollfd pfd;
	struct stat sts;
	char path[32];

	if (!peer->region)
		return true;

	if (peer->pid_fd >= 0) {
		pfd.fd = peer->pid_fd;
		pfd.events = POLLIN;
		pfd.revents = 0;
		return poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN);
	}

	snprintf(path, sizeof(path), "/proc/%d", peer->region->pid);
	return stat(path, &sts) == -1 && errno == ENOENT;
}

static bool smr_peer_check(struct smr_ep *ep, int16_t id)
{
	uint8_t *state = &ep->peer_state[id];

	if (*state == SMR_PEER_UNKNOWN)
		*state = smr_peer_dead(ep, id) ? SMR_PEER_DEAD : SMR_PEER_ALIVE;

	return *state == SMR_PEER_DEAD;
}

static void smr_purge_deferred(struct smr_ep *ep, int16_t peer);

static void smr_ifm_abort_dead(struct smr_ep *ep)
{
	struct smr_cmd_ctx *cmd_ctx;
	struct smr_pend_entry *pend, *async;
	struct dlist_entry *tmp, *async_tmp;
	int i, ret;

	dlist_foreach_container_safe(&ep->ifm_list, struct smr_pend_entry,
				     pend, ifm_entry, tmp) {
		if (ep->peer_state[pend->ifm_peer] != SMR_PEER_DEAD)
			continue;

		if (pend->dsa_busy)
			continue;

		dlist_remove_init(&pend->ifm_entry);
		dlist_foreach_container_safe(&ep->async_cpy_list,
					     struct smr_pend_entry, async,
					     entry, async_tmp) {
			if (async == pend)
				dlist_remove(&async->entry);
		}

		if (pend->rx_entry && pend->rx_entry->peer_context) {
			cmd_ctx = pend->rx_entry->peer_context;
			cmd_ctx->cmd->hdr.smr_flags |= SMR_OP_ERROR;
			cmd_ctx->pend = NULL;
			ofi_buf_free(pend);
			continue;
		}

		ret = smr_write_err_comp(ep->util_ep.rx_cq, pend->comp_ctx,
					 pend->comp_flags, 0, -FI_ECONNRESET);
		if (ret) {
			FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
				"unable to report an aborted receive\n");
		}
		if (pend->rx_entry)
			ep->srx->owner_ops->free_entry(pend->rx_entry);
		ofi_buf_free(pend);
	}

	for (i = 0; i < smr_max_peers; i++) {
		if (ep->peer_state[i] != SMR_PEER_DEAD)
			continue;

		smr_purge_deferred(ep, i);
		smr_ifm_set(ep, i, SMR_IFM_FREE);
	}
	ret = smr_reclaim_ifbs(ep->region, ep->peer_state);
	if (ret) {
		FI_INFO(&smr_prov, FI_LOG_EP_CTRL,
			"reclaimed %d buffers of dead peers\n", ret);
	}
}

static void smr_ifm_abort_peer(struct smr_ep *ep, int16_t peer)
{
	ep->peer_state[peer] = SMR_PEER_DEAD;
	smr_ifm_abort_dead(ep);
	ep->peer_state[peer] = SMR_PEER_UNKNOWN;
}

static void smr_ifm_scan(struct smr_ep *ep)
{
	struct smr_pend_entry *pend;
	int16_t owner;
	bool dead = false;
	int i;

	dlist_foreach_container(&ep->ifm_list, struct smr_pend_entry, pend,
				ifm_entry)
		dead |= smr_peer_check(ep, pend->ifm_peer);

	for (i = 0; i < SMR_IFB_POOL_SIZE; i++) {
		owner = smr_ifb_slotmap_owner(&smr_ifb_pool(ep->region)->map,
					      i);
		if (owner != OFI_SLOT_NO_OWNER)
			dead |= smr_peer_check(ep, owner);
	}

	if (dead)
		smr_ifm_abort_dead(ep);

	memset(ep->peer_state, SMR_PEER_UNKNOWN, smr_max_peers);
}

static ssize_t smr_start_fill(struct smr_ep *ep, struct smr_cmd *cmd,
			      struct fi_peer_rx_entry *rx_entry,
			      struct ofi_mr **mr, struct iovec *iov,
			      size_t iov_count);

static ssize_t smr_start_rx_ifm(struct smr_ep *ep, struct smr_cmd *cmd,
			     struct fi_peer_rx_entry *rx_entry,
			     struct ofi_mr **mr, struct iovec *iov,
			     size_t iov_count, bool copy_first)
{
	struct smr_pend_entry *pend = NULL;
	struct iovec sar_iov[SMR_IOV_LIMIT];
	ssize_t ret = FI_SUCCESS;

	memcpy(sar_iov, iov, sizeof(*iov) * iov_count);
	(void) ofi_truncate_iov(sar_iov, &iov_count, cmd->hdr.size);

	pend = ofi_buf_alloc(ep->pend_pool);
	assert(pend);

	cmd->hdr.rx_ctx = (uintptr_t) pend;

	smr_init_rx_pend(pend, cmd, rx_entry, mr, sar_iov, iov_count);
	if (smr_env.use_dsa_sar && ofi_mr_all_host(pend->mr, pend->iov_count))
		pend->sar_copy_fn = &smr_dsa_copy_sar;
	else
		pend->sar_copy_fn = &smr_copy_sar;

	if (copy_first)
		ret = smr_try_copy_rx_sar(ep, pend);

	if (pend->bytes_done == cmd->hdr.size) {
		cmd->hdr.rx_ctx = 0;
		ofi_buf_free(pend);
		ret = FI_SUCCESS;
	} else if (ret && ret != -FI_EBUSY && ret != -FI_EAGAIN) {
		cmd->hdr.rx_ctx = 0;
		ofi_buf_free(pend);
	} else {
		smr_ifm_start(ep, pend);
	}

	return ret;
}

static ssize_t smr_progress_sar(struct smr_ep *ep, struct smr_cmd *cmd,
				struct fi_peer_rx_entry *rx_entry,
				struct ofi_mr **mr, struct iovec *iov,
				size_t iov_count)
{
	if (!cmd->data.buf_batch_size)
		return smr_start_fill(ep, cmd, rx_entry, mr, iov, iov_count);

	return smr_start_rx_ifm(ep, cmd, rx_entry, mr, iov, iov_count, true);
}

static bool smr_is_rma_op(uint32_t op)
{
	return op == ofi_op_write || op == ofi_op_read_req;
}

static bool smr_rx_all_host(struct ofi_mr **mr, struct iovec *iov,
			    size_t iov_count, size_t size)
{
	size_t i, len = 0;

	if (!mr)
		return true;

	for (i = 0; i < iov_count && len < size; i++) {
		if (mr[i] && mr[i]->iface != FI_HMEM_SYSTEM)
			return false;
		len += iov[i].iov_len;
	}
	return true;
}

static bool smr_rx_ipc_usable(struct smr_ep *ep, struct smr_cmd *cmd,
			      struct ofi_mr *mr, size_t iov_count)
{
	return iov_count == 1 && mr && ofi_hmem_is_ipc_enabled(mr->iface) &&
	       (mr->flags & FI_HMEM_DEVICE_ONLY) &&
	       smr_ipc_valid(ep, smr_peer_region(ep, cmd->hdr.rx_id),
			     cmd->hdr.rx_id, cmd->hdr.tx_id);
}

static ssize_t smr_start_fill(struct smr_ep *ep, struct smr_cmd *cmd,
			      struct fi_peer_rx_entry *rx_entry,
			      struct ofi_mr **mr, struct iovec *iov,
			      size_t iov_count)
{
	size_t batches = (cmd->hdr.size + SMR_IFB_SIZE - 1) / SMR_IFB_SIZE;

	cmd->data.buf_batch_size = smr_get_fill_ifbs(
			ep->region, cmd->hdr.rx_id,
			MIN(ep->region->max_ifb_per_peer, batches),
			cmd->data.ifb);
	if (!cmd->data.buf_batch_size)
		return -FI_ENOMEM;

	cmd->hdr.proto = smr_proto_sar;
	smr_eager_set(cmd, SMR_IFM_READY);
	return smr_start_rx_ifm(ep, cmd, rx_entry, mr, iov, iov_count,
			     cmd->hdr.op == ofi_op_read_req);
}

static ssize_t smr_export_rx_ipc(struct smr_ep *ep, struct smr_cmd *cmd,
				 struct fi_peer_rx_entry *rx_entry,
				 struct ofi_mr **mr, struct iovec *iov,
				 size_t iov_count)
{
	struct smr_pend_entry *pend;
	struct iovec dst[SMR_IOV_LIMIT];

	memcpy(dst, iov, sizeof(*iov) * iov_count);
	(void) ofi_truncate_iov(dst, &iov_count, cmd->hdr.size);
	if (ofi_total_iov_len(dst, iov_count) < cmd->hdr.size)
		return -FI_ETRUNC;

	if (!smr_rx_ipc_usable(ep, cmd, mr[0], iov_count) ||
	    smr_export_ipc(cmd, dst[0].iov_base, cmd->hdr.size, mr[0]->iface,
			   mr[0]->device))
		return smr_start_fill(ep, cmd, rx_entry, mr, dst, iov_count);

	pend = ofi_buf_alloc(ep->pend_pool);
	if (!pend)
		return -FI_ENOMEM;

	smr_init_rx_pend(pend, cmd, rx_entry, mr, dst, iov_count);
	cmd->hdr.rx_ctx = (uintptr_t) pend;
	cmd->hdr.smr_flags |= SMR_RX_EXPORT_IPC;
	smr_ifm_start(ep, pend);
	return FI_SUCCESS;
}

static int smr_rma_copy_device(struct smr_ep *ep, struct smr_cmd *cmd,
			       struct ofi_mr *mr, struct iovec *dst,
			       struct iovec *src, size_t src_count,
			       char *bounce)
{
	struct smr_region *peer_smr = smr_peer_region(ep, cmd->hdr.rx_id);
	struct ofi_xpmem_client *xpmem =
		&smr_peer_data(ep->region)[cmd->hdr.rx_id].xpmem;
	bool to_peer = cmd->hdr.op == ofi_op_read_req;
	struct iovec chunk_src[SMR_IOV_LIMIT], host;
	size_t off, n, chunk_count, idx = 0, src_off = 0;
	ssize_t copied;
	int ret;

	for (off = 0; off < dst->iov_len; off += n) {
		n = MIN(dst->iov_len - off, SMR_IFB_SIZE);
		ret = ofi_copy_iov_desc(chunk_src, NULL, &chunk_count, src,
					NULL, src_count, &idx, &src_off, n);
		if (ret)
			return ret;

		host.iov_base = bounce;
		host.iov_len = n;
		if (to_peer) {
			copied = ofi_copy_from_hmem_iov(bounce, n, mr->iface,
							mr->device, dst, 1,
							off);
			if (copied < 0)
				return (int) copied;
			if ((size_t) copied != n)
				return -FI_ETRUNC;
		}

		ret = ofi_shm_p2p_copy(xpmem->avail ? FI_SHM_P2P_XPMEM :
				       FI_SHM_P2P_CMA, &host, 1, chunk_src,
				       chunk_count, n, peer_smr->pid, to_peer,
				       xpmem);
		if (ret)
			return ret;

		if (!to_peer) {
			copied = ofi_copy_to_hmem_iov(mr->iface, mr->device,
						      dst, 1, off, bounce, n);
			if (copied < 0)
				return (int) copied;
			if ((size_t) copied != n)
				return -FI_ETRUNC;
		}
	}

	return FI_SUCCESS;
}

static ssize_t smr_rma_copy_hmem(struct smr_ep *ep, struct smr_cmd *cmd,
				 struct ofi_mr **mr, struct iovec *iov,
				 size_t iov_count)
{
	struct smr_region *peer_smr = smr_peer_region(ep, cmd->hdr.rx_id);
	struct ofi_xpmem_client *xpmem =
		&smr_peer_data(ep->region)[cmd->hdr.rx_id].xpmem;
	struct iovec dst[SMR_IOV_LIMIT], src[SMR_IOV_LIMIT];
	struct smr_unexp_buf *bounce;
	size_t i, src_count, src_idx = 0, src_off = 0;
	int ret = FI_SUCCESS;

	memcpy(dst, iov, sizeof(*iov) * iov_count);
	(void) ofi_truncate_iov(dst, &iov_count, cmd->hdr.size);
	if (ofi_total_iov_len(dst, iov_count) < cmd->hdr.size)
		return -FI_ETRUNC;

	bounce = ofi_buf_alloc(ep->unexp_buf_pool);
	if (!bounce)
		return -FI_ENOMEM;

	for (i = 0; i < iov_count && !ret; i++) {
		if (!dst[i].iov_len)
			continue;

		ret = ofi_copy_iov_desc(src, NULL, &src_count, cmd->data.iov,
					NULL, cmd->data.iov_count, &src_idx,
					&src_off, dst[i].iov_len);
		if (ret)
			break;

		if (mr && mr[i] && mr[i]->iface != FI_HMEM_SYSTEM)
			ret = smr_rma_copy_device(ep, cmd, mr[i], &dst[i], src,
						  src_count, bounce->buf);
		else
			ret = ofi_shm_p2p_copy(xpmem->avail ?
					       FI_SHM_P2P_XPMEM :
					       FI_SHM_P2P_CMA, &dst[i], 1, src,
					       src_count, dst[i].iov_len,
					       peer_smr->pid,
					       cmd->hdr.op == ofi_op_read_req,
					       xpmem);
	}

	ofi_buf_free(bounce);
	return ret;
}

static ssize_t smr_progress_iov_hmem(struct smr_ep *ep, struct smr_cmd *cmd,
				     struct fi_peer_rx_entry *rx_entry,
				     struct ofi_mr **mr, struct iovec *iov,
				     size_t iov_count)
{
	ssize_t ret;

	if (smr_is_rma_op(cmd->hdr.op))
		ret = smr_rma_copy_hmem(ep, cmd, mr, iov, iov_count);
	else
		ret = smr_export_rx_ipc(ep, cmd, rx_entry, mr, iov,
					iov_count);
	if (ret)
		cmd->hdr.smr_flags |= SMR_OP_ERROR;
	return ret;
}

static int smr_ipc_async_copy(struct smr_ep *ep, struct smr_cmd *cmd,
			      struct fi_peer_rx_entry *rx_entry,
			      struct ofi_mr_entry *mr_entry,
			      struct iovec *iov, size_t iov_count, void *ptr)
{
	struct smr_pend_entry *ipc_entry;
	enum fi_hmem_iface iface = cmd->data.ipc_info.iface;
	uint64_t device = cmd->data.ipc_info.device;
	int ret;

	ipc_entry = ofi_buf_alloc(ep->pend_pool);
	if (!ipc_entry)
		return -FI_ENOMEM;

	cmd->hdr.rx_ctx = (uintptr_t) ipc_entry;
	smr_init_rx_pend(ipc_entry, cmd, rx_entry, NULL, iov, iov_count);
	ipc_entry->ipc_entry = mr_entry;

	ret = ofi_create_async_copy_event(iface, device,
					  &ipc_entry->async_event);
	if (ret < 0)
		goto fail;

	if (cmd->hdr.op == ofi_op_read_req) {
		ret = ofi_async_copy_from_hmem_iov(ptr, cmd->hdr.size,
						   iface, device, iov,
						   iov_count, 0,
						   ipc_entry->async_event);
	} else {
		ret = ofi_async_copy_to_hmem_iov(iface, device, iov, iov_count,
						 0, ptr, cmd->hdr.size,
						 ipc_entry->async_event);
	}
	if (ret < 0)
		goto fail;

	dlist_insert_tail(&ipc_entry->entry, &ep->async_cpy_list);
	return FI_SUCCESS;

fail:
	cmd->hdr.rx_ctx = 0;
	ofi_buf_free(ipc_entry);
	return ret;
}

static ssize_t smr_ipc_copy(struct smr_ep *ep, struct smr_cmd *cmd,
			    struct fi_peer_rx_entry *rx_entry,
			    struct iovec *iov, size_t iov_count, bool async)
{
	void *ptr;
	int ret;
	struct ofi_mr_entry *mr_entry;
	struct smr_domain *domain;

	domain = container_of(ep->util_ep.domain, struct smr_domain,
			      util_domain);

	if (cmd->data.ipc_info.iface == FI_HMEM_ZE)
		ze_set_pid_fd((void **) &cmd->data.ipc_info.ipc_handle,
			      ep->map->peers[cmd->hdr.rx_id].pid_fd);

	//TODO disable IPC if more than 1 interface is initialized
	ret = ofi_ipc_cache_search(domain->ipc_cache, cmd->hdr.rx_id,
				   &cmd->data.ipc_info, &mr_entry);
	if (ret)
		goto out;

	ptr = (char *) (uintptr_t) mr_entry->info.mapped_addr +
		(uintptr_t) cmd->data.ipc_info.offset;

	if (async) {
		ret = smr_ipc_async_copy(ep, cmd, rx_entry, mr_entry, iov,
					 iov_count, ptr);
		if (ret)
			goto uncache;
		return FI_SUCCESS;
	}

	if (cmd->hdr.op == ofi_op_read_req) {
		ret = ofi_copy_from_hmem_iov(ptr, cmd->hdr.size,
					     cmd->data.ipc_info.iface,
					     cmd->data.ipc_info.device, iov,
					     iov_count, 0);
	} else {
		ret = ofi_copy_to_hmem_iov(cmd->data.ipc_info.iface,
					   cmd->data.ipc_info.device, iov,
					   iov_count, 0, ptr, cmd->hdr.size);
	}

	if (ret == cmd->hdr.size)
		ret = FI_SUCCESS;
	else if (ret > 0)
		ret = -FI_ETRUNC;
uncache:
	ofi_mr_cache_delete(domain->ipc_cache, mr_entry);
out:
	if (ret)
		cmd->hdr.smr_flags |= SMR_OP_ERROR;

	return ret;
}

static ssize_t smr_progress_ipc(struct smr_ep *ep, struct smr_cmd *cmd,
				struct fi_peer_rx_entry *rx_entry,
				struct ofi_mr **mr, struct iovec *iov,
				size_t iov_count)
{
	return smr_ipc_copy(ep, cmd, rx_entry, iov, iov_count,
			    ofi_hmem_async_copy_enabled(
					cmd->data.ipc_info.iface));
}

typedef ssize_t (*smr_progress_func)(
	struct smr_ep *ep, struct smr_cmd *cmd,
	struct fi_peer_rx_entry *rx_entry, struct ofi_mr **mr,
	struct iovec *iov, size_t iov_count);

static smr_progress_func smr_progress_ops[smr_proto_max] = {
	[smr_proto_inline] = &smr_progress_inline,
	[smr_proto_inject] = &smr_progress_inject,
	[smr_proto_iov] = &smr_progress_iov,
	[smr_proto_sar] = &smr_progress_sar,
	[smr_proto_ipc] = &smr_progress_ipc,
};

static void smr_do_atomic(struct smr_cmd *cmd, void *src, struct ofi_mr *dst_mr,
			  void *dst, void *cmp, enum fi_datatype datatype,
			  enum fi_op op, size_t cnt)
{
	char tmp_result[SMR_INJECT_SIZE];
	char tmp_dst[SMR_INJECT_SIZE];
	char *cpy_dst;
	int ret;

	if (dst_mr && dst_mr->iface != FI_HMEM_SYSTEM) {
		ret = ofi_copy_from_hmem(dst_mr->iface, dst_mr->device, tmp_dst,
					 dst, cnt * ofi_datatype_size(datatype));
		if (ret)
			FI_WARN(&smr_prov, FI_LOG_EP_DATA,
				"Error copying from device to host buffer\n");
		cpy_dst = tmp_dst;
	} else {
		cpy_dst = dst;
	}

	if (ofi_atomic_isswap_op(op)) {
		ofi_atomic_swap_handler(op, datatype, cpy_dst, src, cmp,
					tmp_result, cnt);
		memcpy(src, tmp_result, cnt * ofi_datatype_size(datatype));
	} else if (cmd->hdr.op == ofi_op_atomic_fetch &&
		   ofi_atomic_isreadwrite_op(op)) {
		if (op == FI_ATOMIC_READ) {
			ofi_atomic_readwrite_handler(op, datatype, cpy_dst,
						     NULL, src, cnt);
		} else {
			ofi_atomic_readwrite_handler(op, datatype, cpy_dst, src,
						     tmp_result, cnt);
			memcpy(src, tmp_result,
			       cnt * ofi_datatype_size(datatype));
		}
	} else if (ofi_atomic_iswrite_op(op)) {
		ofi_atomic_write_handler(op, datatype, cpy_dst, src, cnt);
	} else {
		FI_WARN(&smr_prov, FI_LOG_EP_DATA,
			"invalid atomic operation\n");
	}

	if (cpy_dst != dst && op != FI_ATOMIC_READ) {
		ret = ofi_copy_to_hmem(dst_mr->iface, dst_mr->device, dst,
				cpy_dst, cnt * ofi_datatype_size(datatype));
		if (ret)
			FI_WARN(&smr_prov, FI_LOG_EP_DATA,
				"Error copying result to device buffer\n");
	}
}

static int smr_progress_inline_atomic(struct smr_cmd *cmd, struct ofi_mr **mr,
				      struct fi_ioc *ioc, size_t ioc_count,
				      size_t *len)
{
	int i;
	uint8_t *src = cmd->data.msg;
	uint8_t *comp = (cmd->hdr.op == ofi_op_atomic_compare) ?
			src + cmd->hdr.size : NULL;

	for (i = *len = 0; i < ioc_count && *len < cmd->hdr.size; i++) {
		smr_do_atomic(cmd, &src[*len], mr[i], ioc[i].addr,
			      comp ? &comp[*len] : NULL, cmd->hdr.datatype,
			      cmd->hdr.atomic_op, ioc[i].count);
		*len += ioc[i].count * ofi_datatype_size(cmd->hdr.datatype);
	}

	if (*len != cmd->hdr.size) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"recv truncated");
		return -FI_ETRUNC;
	}
	return FI_SUCCESS;
}

static int smr_progress_inject_atomic(struct smr_cmd *cmd, struct ofi_mr **mr,
				      struct fi_ioc *ioc, size_t ioc_count,
				      size_t *len, struct smr_ep *ep)
{
	struct smr_inject_buf *tx_buf;
	uint8_t *src, *comp;
	int i;

	if (cmd->hdr.smr_flags & SMR_RETURN_CMD)
		tx_buf = smr_get_ptr(smr_peer_region(ep, cmd->hdr.rx_id),
				     cmd->hdr.proto_data);
	else
		tx_buf = smr_get_ptr(ep->region, cmd->hdr.proto_data);

	switch (cmd->hdr.op) {
	case ofi_op_atomic_compare:
		src = tx_buf->buf;
		comp = tx_buf->comp;
		break;
	default:
		src = tx_buf->data;
		comp = NULL;
		break;
	}

	for (i = *len = 0; i < ioc_count && *len < cmd->hdr.size; i++) {
		smr_do_atomic(cmd, &src[*len], mr[i], ioc[i].addr,
			      comp ? &comp[*len] : NULL, cmd->hdr.datatype,
			      cmd->hdr.atomic_op, ioc[i].count);
		*len += ioc[i].count * ofi_datatype_size(cmd->hdr.datatype);
	}

	if (!(cmd->hdr.smr_flags & SMR_RETURN_CMD))
		smr_return_inject_buf(ep->region, tx_buf);

	if (*len != cmd->hdr.size) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL, "recv truncated");
		return -FI_ETRUNC;
	}

	return FI_SUCCESS;
}

static ssize_t smr_copy_atomic_rx_sar(struct smr_ep *ep,
				      struct smr_pend_entry *pend)
{
	struct smr_cmd *cmd = pend->cmd;
	struct smr_ifb *ifb;
	size_t dt_size = ofi_datatype_size(cmd->hdr.datatype);
	size_t chunk_cap = (cmd->hdr.op == ofi_op_atomic_compare) ?
			   SMR_IFB_SIZE / 2 : SMR_IFB_SIZE;
	size_t chunk_len = MIN(cmd->hdr.size - pend->bytes_done, chunk_cap);
	size_t copied = 0, skip = pend->bytes_done, len, step;
	uint8_t *src, *comp;
	size_t i;

	if (OFI_UNLIKELY(!dt_size))
		return -FI_EINVAL;

	ifb = smr_ifb_addr_at(ep->region, cmd->data.ifb[0]);
	src = (uint8_t *) ifb->buf;
	comp = (cmd->hdr.op == ofi_op_atomic_compare) ?
	       src + SMR_IFB_SIZE / 2 : NULL;

	for (i = 0; i < pend->iov_count && copied < chunk_len; i++) {
		if (skip >= pend->iov[i].iov_len) {
			skip -= pend->iov[i].iov_len;
			continue;
		}
		len = MIN(pend->iov[i].iov_len - skip, chunk_len - copied);
		while (len) {
			step = MIN(len, SMR_INJECT_SIZE);
			smr_do_atomic(cmd, src + copied, pend->mr[i],
				      (char *) pend->iov[i].iov_base + skip,
				      comp ? comp + copied : NULL,
				      cmd->hdr.datatype, cmd->hdr.atomic_op,
				      step / dt_size);
			copied += step;
			skip += step;
			len -= step;
		}
		skip = 0;
	}

	pend->bytes_done += copied;
	if (copied != chunk_len)
		return -FI_ETRUNC;

	return FI_SUCCESS;
}

static int smr_progress_sar_atomic(struct smr_ep *ep, struct smr_cmd *cmd,
				   struct ofi_mr **mr, struct fi_ioc *ioc,
				   size_t ioc_count, size_t *total_len)
{
	struct smr_pend_entry *pend;
	struct iovec sar_iov[SMR_IOV_LIMIT];
	size_t dt_size = ofi_datatype_size(cmd->hdr.datatype);
	ssize_t ret;

	if (!dt_size)
		return -FI_EINVAL;

	ofi_ioc_to_iov(ioc, sar_iov, ioc_count, dt_size);
	(void) ofi_truncate_iov(sar_iov, &ioc_count, cmd->hdr.size);

	pend = ofi_buf_alloc(ep->pend_pool);
	if (!pend)
		return -FI_ENOMEM;

	cmd->hdr.rx_ctx = (uintptr_t) pend;
	smr_init_rx_pend(pend, cmd, NULL, mr, sar_iov, ioc_count);
	pend->sar_copy_fn = &smr_copy_atomic_rx_sar;

	ret = smr_try_copy_rx_sar(ep, pend);
	if (pend->bytes_done == cmd->hdr.size) {
		*total_len = pend->bytes_done;
		cmd->hdr.rx_ctx = 0;
		ofi_buf_free(pend);
		ret = FI_SUCCESS;
	} else if (ret && ret != -FI_EBUSY && ret != -FI_EAGAIN) {
		cmd->hdr.rx_ctx = 0;
		ofi_buf_free(pend);
	} else {
		smr_ifm_start(ep, pend);
	}

	return (int) ret;
}

static int smr_start_common(struct smr_ep *ep, struct smr_cmd *cmd,
			    struct fi_peer_rx_entry *rx_entry)
{
	struct smr_pend_entry *pend;
	uint64_t comp_flags;
	void *comp_buf;
	int ret;
	bool return_cmd = cmd->hdr.smr_flags & SMR_RETURN_CMD;

	rx_entry->peer_context = NULL;
	assert (cmd->hdr.proto < smr_proto_max);
	ret = smr_progress_ops[cmd->hdr.proto](
					ep, cmd, rx_entry,
					(struct ofi_mr **) rx_entry->desc,
					rx_entry->iov, rx_entry->count);
	if (!cmd->hdr.rx_ctx) {
		comp_buf = rx_entry->iov[0].iov_base;
		comp_flags = smr_rx_cq_flags(rx_entry->flags,
					     cmd->hdr.smr_flags);
		if (ret) {
			FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
				"error processing op\n");
			ret = smr_write_err_comp(ep->util_ep.rx_cq,
						 rx_entry->context,
						 comp_flags, rx_entry->tag,
						 ret);
		} else {
			ret = smr_complete_rx(ep, rx_entry->context,
					      cmd->hdr.op, comp_flags,
					      cmd->hdr.size, comp_buf,
					      cmd->hdr.rx_id, cmd->hdr.tag,
					      cmd->hdr.cq_data);
		}
		if (ret) {
			FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
				"unable to process rx completion\n");
		}
		ep->srx->owner_ops->free_entry(rx_entry);
	} else if (cmd->hdr.proto == smr_proto_sar) {
		pend = (struct smr_pend_entry *) cmd->hdr.rx_ctx;
		if (pend->sar_copy_fn == &smr_dsa_copy_sar)
			return_cmd = false;
	} else if (cmd->hdr.proto == smr_proto_ipc && cmd->hdr.rx_ctx) {
		return_cmd = false;
	}

	if (return_cmd)
		smr_return_cmd(ep, cmd);
	return ret;
}

static int smr_copy_saved(struct smr_cmd_ctx *cmd_ctx,
			  struct fi_peer_rx_entry *rx_entry)
{
	struct smr_unexp_buf *buf;
	struct smr_pend_entry *sar_entry;
	size_t bytes = 0;
	uint64_t comp_flags;
	int ret;

	comp_flags = smr_rx_cq_flags(rx_entry->flags,
				     cmd_ctx->cmd->hdr.smr_flags);
	if (cmd_ctx->cmd->hdr.smr_flags & SMR_OP_ERROR) {
		while (!slist_empty(&cmd_ctx->buf_list)) {
			slist_remove_head_container(&cmd_ctx->buf_list,
						    struct smr_unexp_buf, buf,
						    entry);
			ofi_buf_free(buf);
		}
		ret = smr_write_err_comp(cmd_ctx->ep->util_ep.rx_cq,
					 rx_entry->context, comp_flags,
					 cmd_ctx->cmd->hdr.tag, -FI_ECONNRESET);
		if (ret) {
			FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
				"unable to report an aborted receive\n");
		}
		cmd_ctx->ep->srx->owner_ops->free_entry(rx_entry);
		return FI_SUCCESS;
	}

	while (!slist_empty(&cmd_ctx->buf_list)) {
		slist_remove_head_container(&cmd_ctx->buf_list,
					    struct smr_unexp_buf, buf, entry);

		bytes += ofi_copy_to_mr_iov((struct ofi_mr **) rx_entry->desc,
					    rx_entry->iov, rx_entry->count,
					    bytes, buf->buf,
					    MIN(cmd_ctx->cmd->hdr.size - bytes,
						SMR_IFB_SIZE));
		ofi_buf_free(buf);
	}

	if (bytes != cmd_ctx->cmd->hdr.size) {
		assert(cmd_ctx->cmd->hdr.proto == smr_proto_sar);
		sar_entry = (struct smr_pend_entry *) cmd_ctx->pend;
		sar_entry->comp_ctx = rx_entry->context;
		sar_entry->comp_flags = comp_flags;

		memcpy(sar_entry->iov, rx_entry->iov,
		       sizeof(*rx_entry->iov) * rx_entry->count);
		sar_entry->iov_count = rx_entry->count;
		(void) ofi_truncate_iov(sar_entry->iov,
					&sar_entry->iov_count,
					cmd_ctx->cmd->hdr.size);
		memcpy(sar_entry->mr, rx_entry->desc,
		       sizeof(*rx_entry->desc) * sar_entry->iov_count);

		if (smr_env.use_dsa_sar && ofi_mr_all_host(sar_entry->mr,
		    sar_entry->iov_count))
			sar_entry->sar_copy_fn = &smr_dsa_copy_sar;
		else
			sar_entry->sar_copy_fn = &smr_copy_sar;
		return FI_SUCCESS;
	}

	ret = smr_complete_rx(cmd_ctx->ep, rx_entry->context,
			      cmd_ctx->cmd->hdr.op, comp_flags,
			      bytes, rx_entry->iov[0].iov_base,
			      cmd_ctx->cmd->hdr.rx_id,
			      cmd_ctx->cmd->hdr.tag,
			      cmd_ctx->cmd->hdr.cq_data);
	if (ret) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"unable to process rx completion\n");
		return ret;
	}
	cmd_ctx->ep->srx->owner_ops->free_entry(rx_entry);

	return FI_SUCCESS;
}

static void smr_peer_deferred_add(struct smr_ep *ep, int16_t peer)
{
	struct smr_peer_data *data = &smr_peer_data(ep->region)[peer];

	data->deferred_cnt++;
	if (data->deferred_cnt >= ep->peer_deferral_limit)
		data->deferred_full = 1;
}

static void smr_peer_deferred_remove(struct smr_ep *ep, int16_t peer)
{
	struct smr_peer_data *data = &smr_peer_data(ep->region)[peer];

	if (data->deferred_cnt)
		data->deferred_cnt--;
	if (data->deferred_cnt < ep->peer_deferral_limit)
		data->deferred_full = 0;
}

static bool smr_peer_blocked(struct smr_ep *ep, int16_t peer)
{
	return smr_ifm_get(ep, peer) != SMR_IFM_FREE ||
	       smr_peer_data(ep->region)[peer].deferred_cnt;
}

static int smr_defer_start(struct smr_ep *ep,
			   struct fi_peer_rx_entry *rx_entry)
{
	struct smr_cmd_ctx *cmd_ctx = rx_entry->peer_context;
	struct smr_deferred *deferred;

	deferred = ofi_buf_alloc(ep->defer_pool);
	if (!deferred)
		return -FI_ENOMEM;

	deferred->rx_entry = rx_entry;
	deferred->cmd = NULL;
	deferred->peer = cmd_ctx->cmd->hdr.rx_id;
	dlist_insert_tail(&deferred->entry, &ep->deferred_list);
	smr_peer_deferred_add(ep, deferred->peer);
	return FI_SUCCESS;
}

static int smr_unexp_run(struct fi_peer_rx_entry *rx_entry)
{
	struct smr_cmd_ctx *cmd_ctx = rx_entry->peer_context;
	int ret;

	if (cmd_ctx->cmd->hdr.smr_flags & SMR_BUFFER_RECV)
		ret = smr_copy_saved(cmd_ctx, rx_entry);
	else
		ret = smr_start_common(cmd_ctx->ep, cmd_ctx->cmd, rx_entry);

	ofi_buf_free(cmd_ctx);
	rx_entry->peer_context = NULL;

	return ret;
}

int smr_unexp_start(struct fi_peer_rx_entry *rx_entry)
{
	struct smr_cmd_ctx *cmd_ctx = rx_entry->peer_context;

	dlist_remove(&cmd_ctx->entry);
	if (!(cmd_ctx->cmd->hdr.smr_flags & SMR_BUFFER_RECV) &&
	    smr_peer_blocked(cmd_ctx->ep, cmd_ctx->cmd->hdr.rx_id) &&
	    !smr_defer_start(cmd_ctx->ep, rx_entry))
		return FI_SUCCESS;

	return smr_unexp_run(rx_entry);
}

static void smr_progress_connreq(struct smr_ep *ep, struct smr_cmd *cmd)
{
	struct smr_region *peer_smr;
	int64_t idx = -1;
	int ret = 0;

	ofi_genlock_lock(&ep->util_ep.av->lock);
	smr_map_add(ep->map, (char *) cmd->data.msg, &idx);

	peer_smr = smr_peer_region(ep, idx);
	if (!peer_smr) {
		ret = smr_map_to_region(ep->map, idx);
		if (ret) {
			FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
				"Could not map peer region\n");
			goto out;
		}
		peer_smr = smr_peer_region(ep, idx);
	}

	assert(peer_smr);
	if (peer_smr->pid != (int) cmd->hdr.cq_data) {
		/* TODO complete in error any non-IFM transfers to or from
		 * the old mapping
		 */
		smr_ifm_abort_peer(ep, idx);
		ofi_genlock_lock(&ep->util_ep.av->lock);
		smr_unmap_region(ep->map, idx, false);
		smr_map_to_region(ep->map, idx);
		ofi_genlock_unlock(&ep->util_ep.av->lock);
		peer_smr = smr_peer_region(ep, idx);
	}

	smr_set_ipc_valid(ep, idx);
	smr_peer_data(ep->region)[idx].id = cmd->hdr.tx_id;
	smr_peer_data(ep->region)[idx].local_region = (uintptr_t) peer_smr;

	assert(ep->map->num_peers > 0);
	ep->region->max_ifb_per_peer =
		smr_ifbs_per_peer(ep->map->num_peers);
	ep->region->ifb_floor =
		MIN(ep->map->num_peers, SMR_IFB_POOL_SIZE);

	//set last to indicate to peer that setup is complete
	smr_peer_data(peer_smr)[cmd->hdr.tx_id].id = idx;
out:
	ofi_genlock_unlock(&ep->util_ep.av->lock);
}

static int smr_unexp_inline(struct smr_ep *ep, struct smr_cmd_ctx *cmd_ctx,
			    struct smr_cmd *cmd)
{
	cmd_ctx->cmd = &cmd_ctx->cmd_cpy;
	memcpy(&cmd_ctx->cmd_cpy, cmd,
		sizeof(cmd->hdr) + cmd->hdr.size);
	return FI_SUCCESS;
}

static int smr_unexp_inject(struct smr_ep *ep, struct smr_cmd_ctx *cmd_ctx,
			    struct smr_cmd *cmd)
{
	struct smr_inject_buf *tx_buf;
	struct smr_unexp_buf *buf;

	cmd->hdr.smr_flags |= SMR_BUFFER_RECV;

	memcpy(&cmd_ctx->cmd_cpy, cmd, sizeof(cmd_ctx->cmd->hdr));
	cmd_ctx->cmd = &cmd_ctx->cmd_cpy;

	if (cmd->hdr.op == ofi_op_read_req) {
		tx_buf = smr_get_ptr(smr_peer_region(ep, cmd->hdr.tx_id),
				     cmd->hdr.proto_data);
	} else {
		tx_buf = smr_get_ptr(ep->region, cmd->hdr.proto_data);
	}

	buf = ofi_buf_alloc(ep->unexp_buf_pool);
	if (!buf) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"Error allocating buffer\n");
		cmd->hdr.smr_flags |= SMR_OP_ERROR;
		ofi_buf_free(cmd_ctx);
		return -FI_ENOMEM;
	}

	memcpy(buf->buf, tx_buf->data, cmd->hdr.size);
	if (cmd->hdr.op != ofi_op_atomic_compare &&
	    cmd->hdr.op != ofi_op_atomic_fetch &&
	    cmd->hdr.op != ofi_op_read_req)
		smr_return_inject_buf(ep->region, tx_buf);

	slist_init(&cmd_ctx->buf_list);
	slist_insert_tail(&buf->entry, &cmd_ctx->buf_list);

	if (cmd->hdr.smr_flags & SMR_RETURN_CMD)
		smr_return_cmd(ep, cmd);

	return FI_SUCCESS;
}

static int smr_unexp_iov(struct smr_ep *ep, struct smr_cmd_ctx *cmd_ctx,
			 struct smr_cmd *cmd)
{
	struct smr_unexp_buf *buf;
	size_t bytes = 0;
	struct iovec iov;
	int ret = FI_SUCCESS;

	if (!(cmd->hdr.smr_flags & SMR_BUFFER_RECV)) {
		cmd_ctx->cmd = cmd;
		return FI_SUCCESS;
	}

	memcpy(&cmd_ctx->cmd_cpy, cmd, sizeof(cmd_ctx->cmd->hdr));
	cmd_ctx->cmd = &cmd_ctx->cmd_cpy;

	while (bytes < cmd_ctx->cmd->hdr.size) {
		buf = ofi_buf_alloc(ep->unexp_buf_pool);
		if (!buf) {
			ret = -FI_ENOMEM;
			goto out;
		}

		iov.iov_base = buf->buf;
		iov.iov_len = SMR_IFB_SIZE;

		cmd->hdr.size = MIN(cmd_ctx->cmd->hdr.size - bytes,
				    SMR_IFB_SIZE);
		ret = smr_progress_iov(ep, cmd, NULL, NULL, &iov, 1);
		if (ret) {
			ofi_buf_free(buf);
			goto out;
		}

		bytes += cmd->hdr.size;
		ofi_consume_iov(cmd->data.iov, &cmd->data.iov_count,
				cmd->hdr.size);

		slist_insert_tail(&buf->entry, &cmd_ctx->buf_list);
	}
out:
	if (ret)
		cmd->hdr.smr_flags |= SMR_OP_ERROR;

	smr_return_cmd(ep, cmd);
	return ret;
}

static int smr_unexp_sar(struct smr_ep *ep, struct smr_cmd_ctx *cmd_ctx,
			 struct smr_cmd *cmd)
{
	struct fi_peer_rx_entry *rx_entry = cmd_ctx->rx_entry;
	struct smr_pend_entry *sar_entry;
	bool rendezvous = !cmd->data.buf_batch_size;
	int ret = FI_SUCCESS;

	cmd->hdr.smr_flags |= SMR_BUFFER_RECV;

	if (rendezvous) {
		cmd->data.buf_batch_size = smr_get_fill_ifbs(
				ep->region, cmd->hdr.rx_id,
				MIN(ep->region->max_ifb_per_peer,
				    (cmd->hdr.size + SMR_IFB_SIZE - 1) /
				    SMR_IFB_SIZE), cmd->data.ifb);
		if (!cmd->data.buf_batch_size) {
			ofi_buf_free(cmd_ctx);
			ret = -FI_ENOMEM;
			cmd->hdr.smr_flags |= SMR_OP_ERROR;
			goto out;
		}
		smr_eager_set(cmd, SMR_IFM_READY);
	}

	cmd_ctx->cmd = &cmd_ctx->cmd_cpy;
	memcpy(&cmd_ctx->cmd_cpy, cmd,
		sizeof(cmd->hdr) + sizeof(cmd->data));

	assert(cmd->hdr.size);
	sar_entry = ofi_buf_alloc(ep->pend_pool);
	if (!sar_entry) {
		ofi_buf_free(cmd_ctx);
		ret = -FI_ENOMEM;
		cmd->hdr.smr_flags |= SMR_OP_ERROR;
		goto out;
	}
	cmd->hdr.rx_ctx = (uintptr_t) sar_entry;

	smr_init_rx_pend(sar_entry, cmd, rx_entry, NULL, NULL, 0);
	smr_ifm_start(ep, sar_entry);
	cmd_ctx->pend = sar_entry;

	if (rendezvous)
		goto out;

	ret = smr_buffer_sar(ep, sar_entry,
				sar_entry->rx_entry->peer_context);
	if (ret == -FI_EAGAIN) {
		dlist_insert_tail(&sar_entry->entry,
					&ep->async_cpy_list);
		return FI_SUCCESS;
	} else if (ret && ret != -FI_EAGAIN) {
		cmd->hdr.smr_flags |= SMR_OP_ERROR;
	}
out:
	assert(cmd->hdr.smr_flags & SMR_RETURN_CMD);
	smr_return_cmd(ep, cmd);
	return FI_SUCCESS;
}

static int smr_unexp_ipc(struct smr_ep *ep, struct smr_cmd_ctx *cmd_ctx,
			 struct smr_cmd *cmd)
{
	struct smr_unexp_buf *buf;
	size_t bytes = 0;
	size_t total_size;
	struct iovec iov;
	int ret = FI_SUCCESS;;

	if (!(cmd->hdr.smr_flags & SMR_BUFFER_RECV)) {
		cmd_ctx->cmd = cmd;
		return FI_SUCCESS;
	}

	cmd_ctx->cmd = &cmd_ctx->cmd_cpy;
	memcpy(&cmd_ctx->cmd_cpy, cmd,
		sizeof(cmd->hdr) + sizeof(cmd->data));

	total_size = cmd_ctx->cmd->hdr.size;

	while (bytes < total_size) {
		buf = ofi_buf_alloc(ep->unexp_buf_pool);
		if (!buf) {
			ret = -FI_ENOMEM;
			goto out;
		}

		iov.iov_base = buf->buf;
		iov.iov_len = SMR_IFB_SIZE;

		cmd_ctx->cmd->hdr.size = MIN(total_size - bytes, SMR_IFB_SIZE);
		cmd_ctx->cmd->data.ipc_info.offset = cmd->data.ipc_info.offset + bytes;

		/* Stage synchronously so the cmd can be returned to the sender
		 * before the receive is posted.
		 */
		ret = smr_ipc_copy(ep, cmd_ctx->cmd, NULL, &iov, 1, false);
		if (ret) {
			ofi_buf_free(buf);
			goto out;
		}

		bytes += cmd_ctx->cmd->hdr.size;
		ofi_consume_iov(cmd->data.iov, &cmd->data.iov_count,
				SMR_IFB_SIZE);

		slist_insert_tail(&buf->entry, &cmd_ctx->buf_list);
	}

	/* Restore original total size */
	cmd_ctx->cmd->hdr.size = total_size;

out:
	if (ret)
		cmd->hdr.smr_flags |= SMR_OP_ERROR;

	smr_return_cmd(ep, cmd);
	return ret;
}

typedef int (*smr_unexp_func)(struct smr_ep *ep, struct smr_cmd_ctx *cmd_ctx,
			      struct smr_cmd *cmd);

static smr_unexp_func smr_unexp_ops[smr_proto_max] = {
	[smr_proto_inline] = &smr_unexp_inline,
	[smr_proto_inject] = &smr_unexp_inject,
	[smr_proto_iov] = &smr_unexp_iov,
	[smr_proto_sar] = &smr_unexp_sar,
	[smr_proto_ipc] = &smr_unexp_ipc,
};

static int smr_alloc_cmd_ctx(struct smr_ep *ep,
			     struct fi_peer_rx_entry *rx_entry,
			     struct smr_cmd *cmd)
{
	struct smr_cmd_ctx *cmd_ctx;
	int ret;

	cmd_ctx = ofi_buf_alloc(ep->cmd_ctx_pool);
	if (!cmd_ctx) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"Error allocating cmd ctx\n");
		return -FI_ENOMEM;
	}
	cmd_ctx->ep = ep;

	rx_entry->peer_context = cmd_ctx;
	cmd_ctx->rx_entry = rx_entry;
	cmd_ctx->cmd = cmd;
	slist_init(&cmd_ctx->buf_list);

	rx_entry->msg_size = cmd->hdr.size;
	if (cmd->hdr.smr_flags & SMR_REMOTE_CQ_DATA) {
		rx_entry->flags |= FI_REMOTE_CQ_DATA;
		rx_entry->cq_data = cmd->hdr.cq_data;
	}

	ret = smr_unexp_ops[cmd->hdr.proto](ep, cmd_ctx, cmd);
	if (ret) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"Error processing unexpected command\n");
		ofi_buf_free(cmd_ctx);
		return ret;
	}

	dlist_insert_tail(&cmd_ctx->entry, &ep->unexp_cmd_list);
	return FI_SUCCESS;
}

static int smr_progress_cmd_msg(struct smr_ep *ep, struct smr_cmd *cmd)
{
	struct fi_peer_match_attr attr;
	struct fi_peer_rx_entry *rx_entry;
	int ret;

	if (cmd->hdr.rx_ctx)
		return smr_progress_pending(ep, cmd);

	attr.addr = ep->map->peers[cmd->hdr.rx_id].fiaddr;
	attr.msg_size = cmd->hdr.size;
	attr.tag = cmd->hdr.tag;
	if (cmd->hdr.op == ofi_op_tagged) {
		ret = ep->srx->owner_ops->get_tag(ep->srx, &attr, &rx_entry);
		if (ret == -FI_ENOENT) {
			ret = smr_alloc_cmd_ctx(ep, rx_entry, cmd);
			if (ret) {
				ep->srx->owner_ops->free_entry(rx_entry);
				return ret;
			}

			ret = ep->srx->owner_ops->queue_tag(rx_entry);
			if (ret) {
				ep->srx->owner_ops->free_entry(rx_entry);
				return ret;
			}
			goto out;
		}
	} else {
		ret = ep->srx->owner_ops->get_msg(ep->srx, &attr, &rx_entry);
		if (ret == -FI_ENOENT) {
			ret = smr_alloc_cmd_ctx(ep, rx_entry, cmd);
			if (ret) {
				ep->srx->owner_ops->free_entry(rx_entry);
				return ret;
			}

			ret = ep->srx->owner_ops->queue_msg(rx_entry);
			if (ret) {
				ep->srx->owner_ops->free_entry(rx_entry);
				return ret;
			}
			goto out;
		}
	}
	if (ret) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL, "Error getting rx_entry\n");
		return ret;
	}
	ret = smr_start_common(ep, cmd, rx_entry);

out:
	return ret < 0 ? ret : 0;
}

static int smr_progress_cmd_rma(struct smr_ep *ep, struct smr_cmd *cmd)
{
	struct smr_domain *domain;
	struct iovec iov[SMR_IOV_LIMIT];
	struct fi_rma_iov *rma_iov;
	size_t iov_count;
	int ret = 0;
	struct ofi_mr *mr[SMR_IOV_LIMIT];
	struct smr_pend_entry *pend;
	bool return_cmd = cmd->hdr.smr_flags & SMR_RETURN_CMD;

	if (cmd->hdr.rx_ctx)
		return smr_progress_pending(ep, cmd);

	domain = container_of(ep->util_ep.domain, struct smr_domain,
			      util_domain);

	ofi_genlock_lock(&domain->util_domain.lock);
	for (iov_count = 0; iov_count < cmd->rma.rma_count; iov_count++) {
		rma_iov = &cmd->rma.rma_iov[iov_count];
		ret = ofi_mr_map_verify(&domain->util_domain.mr_map,
					(uintptr_t *) &(rma_iov->addr),
					rma_iov->len, rma_iov->key,
					ofi_rx_mr_reg_flags(cmd->hdr.op, 0),
					(void **) &mr[iov_count]);
		if (ret)
			break;

		iov[iov_count].iov_base = (void *)(uintptr_t) rma_iov->addr;
		iov[iov_count].iov_len = rma_iov->len;
	}
	ofi_genlock_unlock(&domain->util_domain.lock);

	if (ret)
		goto out;

	assert(cmd->hdr.proto < smr_proto_max);
	ret = smr_progress_ops[cmd->hdr.proto](ep, cmd, NULL, mr, iov,
					       iov_count);

	if (cmd->hdr.rx_ctx) {
		if (cmd->hdr.proto == smr_proto_sar) {
			pend = (struct smr_pend_entry *) cmd->hdr.rx_ctx;
			if (pend->sar_copy_fn == &smr_dsa_copy_sar)
				return_cmd = false;
		} else if (cmd->hdr.proto == smr_proto_ipc) {
			return_cmd = false;
		}
		goto out;
	}

	if (ret) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"error processing rma op\n");
		ret = smr_write_err_comp(ep->util_ep.rx_cq, NULL,
					 smr_rx_cq_flags(0, cmd->hdr.smr_flags),
					 0, ret);
	} else {
		ret = smr_complete_rx(ep, NULL, cmd->hdr.op,
				      smr_rx_cq_flags(0, cmd->hdr.smr_flags),
				      cmd->hdr.size,
				      iov_count ? iov[0].iov_base : NULL,
				      cmd->hdr.rx_id, 0, cmd->hdr.cq_data);
	}
	if (ret) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"unable to process rx completion\n");
	}

out:
	if (return_cmd)
		smr_return_cmd(ep, cmd);
	return ret;
}

static int smr_progress_cmd_atomic(struct smr_ep *ep, struct smr_cmd *cmd)
{
	struct smr_domain *domain;
	struct ofi_mr *mr[SMR_IOV_LIMIT];
	struct fi_ioc ioc[SMR_IOV_LIMIT];
	struct fi_rma_ioc *rma_ioc;
	size_t ioc_count, dt_size, total_len = 0;
	int err = 0, ret = 0;

	if (cmd->hdr.rx_ctx)
		return smr_progress_pending(ep, cmd);

	domain = container_of(ep->util_ep.domain, struct smr_domain,
			      util_domain);

	dt_size = ofi_datatype_size(cmd->hdr.datatype);
	ofi_genlock_lock(&domain->util_domain.lock);
	for (ioc_count = 0; ioc_count < cmd->rma.rma_count; ioc_count++) {
		rma_ioc = &cmd->rma.rma_ioc[ioc_count];
		ret = ofi_mr_map_verify(&domain->util_domain.mr_map,
					(uintptr_t *) &(rma_ioc->addr),
					rma_ioc->count * dt_size,
					rma_ioc->key,
					ofi_rx_mr_reg_flags(cmd->hdr.op,
							    cmd->hdr.atomic_op),
					(void **) &mr[ioc_count]);
		if (ret)
			break;

		ioc[ioc_count].addr = (void *)(uintptr_t) rma_ioc->addr;
		ioc[ioc_count].count = rma_ioc->count;
	}
	ofi_genlock_unlock(&domain->util_domain.lock);

	if (ret)
		goto out;

	switch (cmd->hdr.proto) {
	case smr_proto_inline:
		err = smr_progress_inline_atomic(cmd, mr, ioc, ioc_count,
						 &total_len);
		break;
	case smr_proto_inject:
		err = smr_progress_inject_atomic(cmd, mr, ioc, ioc_count,
						 &total_len, ep);
		break;
	case smr_proto_sar:
		err = smr_progress_sar_atomic(ep, cmd, mr, ioc, ioc_count,
					      &total_len);
		break;
	default:
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"unidentified operation type\n");
		err = -FI_EINVAL;
	}

	if (cmd->hdr.rx_ctx)
		goto out;

	if (err) {
		cmd->hdr.smr_flags |= SMR_OP_ERROR;
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"error processing atomic op\n");
		ret = smr_write_err_comp(ep->util_ep.rx_cq, NULL,
					 smr_rx_cq_flags(0,
					 cmd->hdr.smr_flags), 0, err);
	} else {
		ret = smr_complete_rx(ep, NULL, cmd->hdr.op,
				      smr_rx_cq_flags(0,
				      cmd->hdr.smr_flags), total_len,
				      ioc_count ? ioc[0].addr : NULL,
				      cmd->hdr.rx_id, 0, cmd->hdr.cq_data);
	}
	if (ret) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"unable to process rx completion\n");
		err = ret;
	}

out:
	if (cmd->hdr.smr_flags & SMR_RETURN_CMD)
		smr_return_cmd(ep, cmd);
	return err;
}

static void smr_ifm_poll(struct smr_ep *ep)
{
	struct smr_pend_entry *pend;
	struct dlist_entry *tmp;

	dlist_foreach_container_safe(&ep->ifm_list, struct smr_pend_entry,
				     pend, ifm_entry, tmp) {
		if (smr_ifm_get(ep, pend->ifm_peer) != SMR_IFM_READY)
			continue;

		smr_ifm_set(ep, pend->ifm_peer, SMR_IFM_ACTIVE);
		smr_progress_pending(ep, pend->cmd);
	}
}

static int smr_dispatch_cmd(struct smr_ep *ep, struct smr_cmd *cmd)
{
	int ret = 0;

	switch (cmd->hdr.op) {
	case ofi_op_msg:
	case ofi_op_tagged:
		ret = smr_progress_cmd_msg(ep, cmd);
		break;
	case ofi_op_write:
	case ofi_op_read_req:
		ret = smr_progress_cmd_rma(ep, cmd);
		break;
	case ofi_op_write_async:
	case ofi_op_read_async:
		ofi_ep_peer_rx_cntr_inc(&ep->util_ep, cmd->hdr.op);
		break;
	case ofi_op_atomic:
	case ofi_op_atomic_fetch:
	case ofi_op_atomic_compare:
		ret = smr_progress_cmd_atomic(ep, cmd);
		break;
	case SMR_OP_MAX + ofi_ctrl_connreq:
		smr_progress_connreq(ep, cmd);
		break;
	default:
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"unidentified operation type\n");
		ret = -FI_EINVAL;
	}
	return ret;
}

static int smr_defer_cmd(struct smr_ep *ep, struct smr_cmd *ce,
			 struct smr_cmd *cmd)
{
	struct smr_deferred *deferred;

	deferred = ofi_buf_alloc(ep->defer_pool);
	if (!deferred)
		return -FI_ENOMEM;

	deferred->rx_entry = NULL;
	deferred->peer = cmd->hdr.rx_id;
	if (ce == cmd) {
		memcpy(&deferred->cmd_cpy, ce, sizeof(*ce));
		deferred->cmd = &deferred->cmd_cpy;
	} else {
		deferred->cmd = cmd;
	}
	dlist_insert_tail(&deferred->entry, &ep->deferred_list);
	smr_peer_deferred_add(ep, deferred->peer);
	return FI_SUCCESS;
}

static void smr_replay_deferred(struct smr_ep *ep)
{
	struct smr_deferred *deferred;
	struct dlist_entry *tmp;
	int ret;

	dlist_foreach_container_safe(&ep->deferred_list, struct smr_deferred,
				     deferred, entry, tmp) {
		if (smr_ifm_get(ep, deferred->peer) != SMR_IFM_FREE)
			continue;

		dlist_remove(&deferred->entry);
		smr_peer_deferred_remove(ep, deferred->peer);
		if (deferred->rx_entry)
			ret = smr_unexp_run(deferred->rx_entry);
		else
			ret = smr_dispatch_cmd(ep, deferred->cmd);
		if (ret && ret != -FI_EAGAIN) {
			FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
				"error processing deferred command\n");
		}
		ofi_buf_free(deferred);
	}
}

static void smr_purge_deferred(struct smr_ep *ep, int16_t peer)
{
	struct smr_deferred *deferred;
	struct dlist_entry *tmp;

	dlist_foreach_container_safe(&ep->deferred_list, struct smr_deferred,
				     deferred, entry, tmp) {
		if (deferred->peer != peer)
			continue;

		dlist_remove(&deferred->entry);
		smr_peer_deferred_remove(ep, peer);
		if (deferred->rx_entry) {
			(void) smr_write_err_comp(ep->util_ep.rx_cq,
						  deferred->rx_entry->context,
						  0, 0, -FI_ECONNRESET);
			ep->srx->owner_ops->free_entry(deferred->rx_entry);
		}
		ofi_buf_free(deferred);
	}
}

static void smr_progress_cmd(struct smr_ep *ep)
{
	struct smr_cmd *ce, *cmd;
	int ret = 0;
	int64_t pos;

	smr_ifm_poll(ep);
	if (!dlist_empty(&ep->deferred_list))
		smr_replay_deferred(ep);

	while (1) {
		if (ep->held_ce) {
			ce = ep->held_ce;
			pos = ep->held_pos;
		} else {
			ret = smr_cmd_queue_head(smr_cmd_queue(ep->region),
						 &ce, &pos);
			if (ret == -FI_ENOENT)
				break;
		}

		cmd = (ce->hdr.smr_flags & SMR_RETURN_CMD) ?
		      (struct smr_cmd *) ce->hdr.entry : ce;
		if (cmd->hdr.op < SMR_OP_MAX &&
		    smr_peer_blocked(ep, cmd->hdr.rx_id)) {
			if (smr_defer_cmd(ep, ce, cmd)) {
				ep->held_ce = ce;
				ep->held_pos = pos;
				break;
			}
			ep->held_ce = NULL;
			smr_cmd_queue_release(smr_cmd_queue(ep->region), ce,
					      pos);
			continue;
		}
		ep->held_ce = NULL;

		ret = smr_dispatch_cmd(ep, cmd);
		smr_cmd_queue_release(smr_cmd_queue(ep->region), ce, pos);
		if (ret) {
			if (ret != -FI_EAGAIN) {
				FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
					"error processing command\n");
			}
			break;
		}
	}
}

static void smr_progress_async_ipc(struct smr_ep *ep,
				   struct smr_pend_entry *ipc_entry)
{
	struct smr_domain *domain;
	enum fi_hmem_iface iface;
	uint64_t device;
	int ret;

	domain = container_of(ep->util_ep.domain, struct smr_domain,
			      util_domain);

	iface = ipc_entry->cmd->data.ipc_info.iface;
	device = ipc_entry->cmd->data.ipc_info.device;

	ret = ofi_async_copy_query(iface, ipc_entry->async_event);
	if (ret == -FI_EBUSY)
		return;

	if (ret) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"async IPC copy failed: %d\n", ret);
		ipc_entry->cmd->hdr.smr_flags |= SMR_OP_ERROR;
	}

	ofi_mr_cache_delete(domain->ipc_cache, ipc_entry->ipc_entry);
	ofi_free_async_copy_event(iface, device, ipc_entry->async_event);

	if (ret) {
		ret = smr_write_err_comp(ep->util_ep.rx_cq,
					ipc_entry->comp_ctx,
					ipc_entry->comp_flags,
					ipc_entry->cmd->hdr.tag, ret);
	} else {
		ret = smr_complete_rx(ep, ipc_entry->comp_ctx,
				      ipc_entry->cmd->hdr.op,
				      ipc_entry->comp_flags,
				      ipc_entry->cmd->hdr.size,
				      ipc_entry->iov[0].iov_base,
				      ipc_entry->cmd->hdr.rx_id,
				      ipc_entry->cmd->hdr.tag,
				      ipc_entry->cmd->hdr.cq_data);
	}
	if (ret) {
		FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
			"unable to process rx completion\n");
	}
	if (ipc_entry->rx_entry)
		ep->srx->owner_ops->free_entry(ipc_entry->rx_entry);

	smr_return_cmd(ep, ipc_entry->cmd);
	dlist_remove(&ipc_entry->entry);
	ofi_buf_free(ipc_entry);
}

static void smr_progress_async_sar(struct smr_ep *ep,
				   struct smr_pend_entry *pend)
{
	ssize_t ret;

	if (pend->rx_entry && pend->rx_entry->peer_context) {
		ret = smr_buffer_sar(ep, pend, pend->rx_entry->peer_context);
		if (ret == -FI_EAGAIN) {
			return;
		} else if (ret && ret != -FI_EAGAIN) {
			pend->cmd->hdr.smr_flags |= SMR_OP_ERROR;
		}
		dlist_remove(&pend->entry);
		smr_return_cmd(ep, pend->cmd);
		return;
	}

	ret = pend->sar_copy_fn(ep, pend);
	if (ret) {
		if (ret == -FI_EAGAIN)
			return;
		/* -FI_EBUSY indicates copy was submitted successfully but will
		 * complete asynchronously through DSA progress
		 */
		if (ret == -FI_EBUSY) {
			dlist_remove(&pend->entry);
			return;
		} else if (ret && ret != -FI_EBUSY) {
			pend->cmd->hdr.smr_flags |= SMR_OP_ERROR;
		}
	}
}

void smr_progress_async(struct smr_ep *ep)
{
	struct smr_pend_entry *async_entry;
	struct dlist_entry *tmp;

	dlist_foreach_container_safe(&ep->async_cpy_list,
				     struct smr_pend_entry,
				     async_entry, entry, tmp) {
		switch (async_entry->cmd->hdr.proto) {
		case smr_proto_ipc:
			smr_progress_async_ipc(ep, async_entry);
			break;
		case smr_proto_sar:
			smr_progress_async_sar(ep, async_entry);
			break;
		default:
			FI_WARN(&smr_prov, FI_LOG_EP_CTRL,
				"unidentified operation type\n");
			assert(0);
		}
	}
}

void smr_ep_progress(struct util_ep *util_ep)
{
	struct smr_ep *ep;

	ep = container_of(util_ep, struct smr_ep, util_ep);

	if (!ep->region)
		return;

	/* ep->srx_lock is used to serialize the message/tag matching.
	 * We keep the lock until the matching is complete. This will
	 * ensure that commands are matched in the order they are
	 * received, if there are multiple progress threads.
	 *
	 * This is the SRX context's lock. When shm owns the SRX it is
	 * shm's own endpoint lock; when shm is a peer provider it is the
	 * owner-provided lock. Locking it here satisfies the util_srx
	 * owner ops (get/queue/free_entry) which assert this lock is held,
	 * and lets shm self-serialize without the owner needing to hold
	 * shm's endpoint lock across fi_cq_read().
	 *
	 * This lock should be low cost because it's only used by this
	 * single process. It is also optimized to be a noop if
	 * multi-threading is disabled.
	 *
	 * Other processes are free to post on the queue without the need
	 * for locking the queue.
	 */
	ofi_genlock_lock(ep->srx_lock);

	/* util_ep.lock serializing shm's tx-completion path against the send path. */
	if (ep->srx_lock != &ep->util_ep.lock)
		ofi_genlock_lock(&ep->util_ep.lock);

	if (smr_env.use_dsa_sar)
		smr_dsa_progress(ep);

	smr_progress_return(ep);

	if (!dlist_empty(&ep->ifm_list) &&
	    ++ep->ifm_scan >= smr_env.ifm_scan_interval) {
		ep->ifm_scan = 0;
		smr_ifm_scan(ep);
	}

	if (!slist_empty(&ep->overflow_list))
		smr_progress_overflow(ep);

	smr_progress_cmd(ep);

	/* always drive forward the ipc list since the completion is
	 * independent of any action by the provider */
	ep->smr_progress_async(ep);

	if (ep->srx_lock != &ep->util_ep.lock)
		ofi_genlock_unlock(&ep->util_ep.lock);

	ofi_genlock_unlock(ep->srx_lock);
}