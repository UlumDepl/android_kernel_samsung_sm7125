/*
 * Copyright (c) 2024 The Linux Foundation. All rights reserved.
 *
 * Permission to use, copy, modify, and/or distribute this software for
 * any purpose with or without fee is hereby granted, provided that the
 * above copyright notice and this permission notice appear in all
 * copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL
 * WARRANTIES WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE
 * AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL
 * DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR
 * PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER
 * TORTIOUS ACTION, ARISING OUT OF OR IN CONNECTION WITH THE USE OR
 * PERFORMANCE OF THIS SOFTWARE.
 */

/**
 * DOC: wma_frame_inject.c
 *
 * This file contains WMA layer frame injection queue management functions.
 * It provides infrastructure for queuing, processing, and transmitting
 * injected 802.11 frames through the firmware interface.
 */

#include "wma.h"
#include "wma_frame_inject.h"
#include "wlan_hdd_frame_inject.h"
#include "wma_api.h"
#include "wma_internal.h"
#include "wmi_unified_api.h"
#include "wmi_unified.h"
#include "qdf_mem.h"
#include "qdf_list.h"
#include "qdf_lock.h"
#include "qdf_status.h"
#include "qdf_trace.h"
#include "qdf_nbuf.h"
#include "qdf_delayed_work.h"
#include "qdf_time.h"
#include "cds_api.h"
#include "cdp_txrx_cmn.h"
#include <linux/mutex.h>
#include <wlan_vdev_mgr_tgt_if_tx_defs.h>
#if defined(CONFIG_HL_SUPPORT)
#include "wlan_tgt_def_config_hl.h"
#else
#include "wlan_tgt_def_config.h"
#endif

#ifdef FEATURE_FRAME_INJECTION_SUPPORT

/*
 * wma_injection_unmap_tx_buf() - Unmap DMA mapping on injection nbuf
 *
 * On LL (low-latency / PCI / SNOC) the WMI layer DMA-maps the tx_frame
 * passed in mgmt_params.  The mapping must be released on completion.
 * On HL (high-latency / SDIO / USB) the frame data is copied inline into
 * the WMI command and no DMA mapping exists, so the unmap is a no-op.
 */
#ifdef CONFIG_HL_SUPPORT
static inline void wma_injection_unmap_tx_buf(qdf_nbuf_t buf)
{
}
#else
static inline void wma_injection_unmap_tx_buf(qdf_nbuf_t buf)
{
	void *qdf_ctx = cds_get_context(QDF_MODULE_ID_QDF_DEVICE);

	if (qdf_ctx && buf)
		qdf_nbuf_unmap_single(qdf_ctx, buf, QDF_DMA_TO_DEVICE);
}
#endif

/* Maximum number of frames in WMA injection queue */
#define WMA_FRAME_INJECT_MAX_QUEUE_SIZE    512

/* Maximum frame size for injection */
#define WMA_FRAME_INJECT_MAX_FRAME_SIZE    2304

/* Timeout for queue processing work in milliseconds */
#define WMA_FRAME_INJECT_QUEUE_TIMEOUT_MS  100

/* Reaper timer interval: how often we scan for stale in-flight nbufs (ms) */
#define WMA_INJECTION_REAPER_INTERVAL_MS   3000

/*
 * Maximum age (in microseconds, QDF log-timestamp units) before an
 * in-flight nbuf is considered abandoned by firmware and reaped.
 * 2 seconds is generous — normal completions arrive in < 50 ms.
 */
#define WMA_INJECTION_NBUF_TIMEOUT_US      2000000ULL

/*
 * Maximum number of in-flight (submitted but uncomplemented) nbufs before
 * we start rejecting new enqueue requests.  Keeps DMA-mapped memory bounded
 * when firmware silently drops completions for the helper STA vdev.
 */
#define WMA_INJECTION_INFLIGHT_HIGH        200

/**
 * struct wma_injection_queue_node - Node for injection queue
 * @node: List node
 * @req: Frame injection request
 * @timestamp: Enqueue timestamp
 * @vdev_id: VDEV ID for the frame
 */
struct wma_injection_queue_node {
	qdf_list_node_t node;
	struct inject_frame_req req;
	uint64_t timestamp;
	uint8_t vdev_id;
};

/**
 * struct wma_injection_queue_ctx - WMA injection queue context
 * @queue: Queue of pending injection requests
 * @queue_lock: Lock for queue operations
 * @queue_size: Current queue size
 * @max_queue_size: Maximum allowed queue size
 * @queue_work: Work item for processing queue
 * @delayed_work: Delayed work item for backpressure handling
 * @stats: Queue statistics
 * @is_initialized: Initialization flag
 */
struct wma_injection_queue_ctx {
	qdf_list_t queue;
	qdf_spinlock_t queue_lock;
	uint32_t queue_size;
	uint32_t max_queue_size;
	qdf_work_t queue_work;
	struct qdf_delayed_work delayed_work;
	struct qdf_delayed_work reaper_work; /* periodic stale-nbuf reaper */
	qdf_atomic_t inflight_count; /* nbufs submitted to FW, not yet completed */
	struct wma_injection_queue_stats stats;
	bool is_initialized;
	bool reaper_started;
};

/* Statistics structure is defined in wma_frame_inject.h */

/* Global injection queue context */
static struct wma_injection_queue_ctx g_wma_injection_ctx;
static bool g_wma_injection_queue_lock_created;

/* Rate-limited WMA injection log helpers */
#define wma_inj_info_rl(params...) QDF_TRACE_INFO_RL(QDF_MODULE_ID_WMA, params)
#define wma_inj_warn_rl(params...) QDF_TRACE_WARN_RL(QDF_MODULE_ID_WMA, params)

/*
 * Toggle for Probe Request broadcast addr2 (SA) matching experiment:
 * true  -> override SA with helper STA vdev MAC (default)
 * false -> preserve legacy monitor vdev 0 MAC for A/B testing
 */
static bool g_inj_match_helper_sa = true;
static uint8_t g_wma_inj_next_slot;
static uint8_t g_wma_inj_slot_gen[256];

/*
 * Keep a small best-effort debug cache so firmware completion status can be
 * correlated with the frame metadata for the corresponding desc_id.
 */
#define WMA_INJECTION_DEBUG_CACHE_SIZE 256
struct wma_injection_debug_info {
	bool valid;
	uint32_t desc_id;
	uint16_t frame_len;
	uint16_t chanfreq;
	uint8_t fc_type;
	uint8_t fc_subtype;
	uint8_t addr1[QDF_MAC_ADDR_SIZE];
	uint8_t addr2[QDF_MAC_ADDR_SIZE];
	uint8_t addr3[QDF_MAC_ADDR_SIZE];
	qdf_nbuf_t tx_buf; /* nbuf passed to WMI; must be unmapped+freed on completion */
	uint64_t submit_ts; /* log-timestamp when submitted to FW */
};

static struct wma_injection_debug_info
	g_wma_injection_debug_cache[WMA_INJECTION_DEBUG_CACHE_SIZE];

/*
 * g_wma_injection_debug_cache is written and freed from three independent
 * contexts: the TX submit path (wma_send_injection_frame_to_fw / cache
 * update on slot reuse), the WMI completion callback
 * (wma_handle_injection_fw_response), and the periodic reaper delayed-work
 * (wma_injection_reaper_work_cb). Without serialization, two of these can
 * observe the same entry->tx_buf as non-NULL at the same time and both call
 * qdf_nbuf_free() on it, corrupting the nbuf pool / crashing the kernel.
 * This lock protects all reads/writes of tx_buf (and the valid/desc_id
 * fields guarding it) in the debug cache.
 *
 * Lifetime: created once on first wma_init_injection_queue() and never
 * destroyed across deinit/re-init (e.g. SSR recovery) cycles. The WMI
 * mgmt-tx completion callback (wma_handle_injection_fw_response) is wired
 * into the generic mgmt-tx completion path in wma_data.c/wma_mgmt.c and is
 * not guaranteed to be quiesced by wma_deinit_injection_queue() alone (it
 * can be driven by a firmware event arriving on another CPU/context right
 * as deinit runs). Destroying the lock at deinit would risk a late
 * completion calling qdf_spin_lock_bh() on an already-destroyed spinlock.
 * Since this is a small static/global lock (not heap allocated), keeping
 * it alive for the life of the module costs nothing and removes that
 * class of bug entirely.
 */
static qdf_spinlock_t g_wma_injection_debug_cache_lock;
static bool g_wma_injection_debug_cache_lock_created;

/*
 * Guards the desc_id allocator state. wma_send_injection_frame_to_fw() is
 * reachable from more than one context (the queue-processing work item and
 * direct injection callers), so plain counter updates are not safe against
 * concurrent callers -- two callers could hand out the same desc_id and
 * collide on the same debug-cache slot. Same create-once/never-destroy
 * lifetime rationale as the debug cache lock above.
 */
static qdf_spinlock_t g_wma_injection_desc_id_lock;
static bool g_wma_injection_desc_id_lock_created;

/*
 * Hidden AP vdev for injection TX on monitor mode.
 *
 * The firmware's mgmt TX handler (FUN_b000fc10, _wlan_send_mgmt_to_host)
 * unconditionally rejects management frames on MONITOR vdevs: the internal
 * vdev-type switch only accepts AP(0), STA(1), IBSS(2), OCB(6) for the
 * normal peer-lookup → WAL-TX path.  MONITOR(3) is shunted to a
 * beacon-only fallback (FUN_b01baa34) that always returns 5 → DISCARD.
 *
 * Work around this by creating a lightweight AP vdev on the same channel
 * as the monitor interface and routing injected frames through it.  The AP
 * vdev has a self-peer (stored at firmware vdev+0xc) so the firmware can
 * schedule and transmit the management frame normally.
 *
 * Lifecycle:
 *   Created lazily on the first injection attempt on a monitor vdev.
 *   Destroyed in wma_deinit_injection_queue() or when the channel changes.
 *   WMI response events for this vdev (create/start/peer_create/up) are
 *   silently dropped by the host because no wlan_objmgr_vdev exists for
 *   the hidden vdev_id.
 */
struct wma_injection_tx_vdev {
	bool created;
	uint8_t vdev_id;
	uint8_t monitor_vdev_id;
	uint32_t chanfreq;
	uint8_t mac_addr[QDF_MAC_ADDR_SIZE];
};

static struct wma_injection_tx_vdev g_inj_tx_vdev;
static int g_inj_tx_vdev_id = 0xFF;
static DEFINE_MUTEX(g_inj_tx_vdev_lock);

static void wma_injection_destroy_tx_vdev_locked(tp_wma_handle wma);
static void wma_injection_destroy_tx_vdev(tp_wma_handle wma);

/**
 * wma_injection_reset_session_state() - Reset per-session static state
 *
 * Called when a new injection TX vdev is being created (fresh session
 * or channel change).  Resets all file-static one-shot logging flags
 * and the send counter so the new session starts clean.
 */
static void wma_injection_reset_session_state(void)
{
	/*
	 * Per-session logging now uses kernel rate-limiting per frame
	 * category, so no static one-shot flags need resetting.
	 *
	 * Do NOT sweep/free nbufs from the debug cache here.
	 * The firmware may still be DMA-reading in-flight buffers;
	 * freeing them would corrupt FW memory and crash.  Stale
	 * nbufs are safely freed by:
	 *   - normal completion handler (wma_handle_injection_fw_response)
	 *   - wma_injection_reaper_work_cb()
	 *   - wma_deinit_injection_queue() at driver shutdown
	 */
}

/**
 * wma_injection_ensure_tx_vdev() - Ensure helper STA vdev exists for TX
 * @wma: WMA handle
 * @mon_vdev_id: monitor vdev id
 * @chanfreq: operating channel frequency in MHz
 * @out_vdev_id: output helper vdev id
 * @out_mac: optional buffer (QDF_MAC_ADDR_SIZE) receiving helper STA MAC
 *
 * Creates (or re-creates on channel change) a firmware-only STA vdev that
 * is used as the TX endpoint for injected management frames.
 *
 * Return: QDF_STATUS_SUCCESS when the helper vdev is ready.
 */
static QDF_STATUS
wma_injection_ensure_tx_vdev(tp_wma_handle wma,
			    uint8_t mon_vdev_id,
			    uint32_t chanfreq,
			    uint8_t *out_vdev_id,
			    uint8_t *out_mac)
{
	struct vdev_create_params vcreate;
	struct vdev_start_params vstart;
	struct peer_create_params pcreate;
	uint8_t *mon_mac;
	uint8_t inj_mac[QDF_MAC_ADDR_SIZE];
	uint8_t vid = 0;
	bool found = false;
	int i;
	QDF_STATUS status;

	if (!wma || !wma->wmi_handle || !out_vdev_id ||
	    mon_vdev_id >= wma->max_bssid || !wma->interfaces[mon_vdev_id].vdev)
		return QDF_STATUS_E_INVAL;

	mutex_lock(&g_inj_tx_vdev_lock);

	if (g_inj_tx_vdev.created) {
		if (g_inj_tx_vdev.chanfreq == chanfreq) {
			*out_vdev_id = g_inj_tx_vdev.vdev_id;
			if (out_mac)
				qdf_mem_copy(out_mac, g_inj_tx_vdev.mac_addr,
					     QDF_MAC_ADDR_SIZE);
			mutex_unlock(&g_inj_tx_vdev_lock);
			return QDF_STATUS_SUCCESS;
		}
		/* Channel changed – tear down and recreate */
		wma_injection_destroy_tx_vdev_locked(wma);
	}

	/*
	 * Firmware vdev array supports IDs 0..(num_vdevs-1).  num_vdevs is
	 * at most CFG_TGT_NUM_VDEV (typically 4) and may be decremented by 1
	 * for NAN → 3.  Use (CFG_TGT_NUM_VDEV - 2) as safe ceiling so we
	 * never exceed the firmware's internal array.
	 */
	{
		int fw_max_vid = CFG_TGT_NUM_VDEV - 2;

		if (fw_max_vid >= (int)wma->max_bssid)
			fw_max_vid = (int)wma->max_bssid - 1;
		for (i = fw_max_vid; i >= 0; i--) {
			if ((uint8_t)i == mon_vdev_id)
				continue;
			if (!wma->interfaces[i].vdev) {
				vid = (uint8_t)i;
				found = true;
				break;
			}
		}
	}
	if (!found) {
		mutex_unlock(&g_inj_tx_vdev_lock);
		wma_err("Injection: no unused vdev slot for TX helper");
		return QDF_STATUS_E_RESOURCES;
	}

	/* New vdev being created — reset session state for a clean start */
	wma_injection_reset_session_state();

	mon_mac = wlan_vdev_mlme_get_macaddr(
			wma->interfaces[mon_vdev_id].vdev);
	if (!mon_mac) {
		mutex_unlock(&g_inj_tx_vdev_lock);
		wma_err("Injection: cannot read monitor vdev MAC");
		return QDF_STATUS_E_FAILURE;
	}
	qdf_mem_copy(inj_mac, mon_mac, QDF_MAC_ADDR_SIZE);
	inj_mac[0] |= 0x02; /* locally-administered */

	/* ---------- 1. VDEV CREATE (STA type) ---------- */
	/*
	 * Use STA, not AP.  AP vdevs trigger firmware beacon-TX-offload
	 * which crashes at _wlan_beacon_tx_offload_handle_beacon because
	 * no beacon template exists.  STA vdevs reach the same peer-lookup
	 * → WAL-TX path in the firmware mgmt TX handler without beacons.
	 */
	qdf_mem_zero(&vcreate, sizeof(vcreate));
	vcreate.vdev_id = vid;
	vcreate.type    = WMI_VDEV_TYPE_STA;
	vcreate.subtype = 0;
	vcreate.nss_2g  = 1;
	vcreate.nss_5g  = 1;
	vcreate.pdev_id = 0;

	smp_store_release(&g_inj_tx_vdev_id, (int)vid);
	status = wmi_unified_vdev_create_send(wma->wmi_handle,
					      inj_mac, &vcreate);
	if (QDF_IS_STATUS_ERROR(status)) {
		smp_store_release(&g_inj_tx_vdev_id, 0xFF);
		mutex_unlock(&g_inj_tx_vdev_lock);
		wma_err("Injection TX vdev create failed: %d", status);
		return status;
	}
	/* Firmware processes WMI commands asynchronously.  Each step must
	 * complete in firmware before the next command references the vdev.
	 * Without these sleeps the mgmt-TX arrives before VDEV_CREATE is
	 * done and firmware asserts in wlan_vdev_find_vdev.
	 */
	msleep(150);

	/* ---------- 2. VDEV START (20 MHz basic mode) ---------- */
	qdf_mem_zero(&vstart, sizeof(vstart));
	vstart.vdev_id            = vid;
	vstart.channel.mhz        = chanfreq;
	vstart.channel.cfreq1     = chanfreq;
	vstart.channel.cfreq2     = 0;
	/* 2.4 GHz → MODE_11G(1), 5 GHz → MODE_11A(0) */
	vstart.channel.phy_mode   = (chanfreq < 4000) ? 1 : 0;
	vstart.channel.maxregpower = 20;
	vstart.channel.maxpower    = 20;
	vstart.beacon_interval    = 0;
	vstart.dtim_period        = 0;

	status = wmi_unified_vdev_start_send(wma->wmi_handle, &vstart);
	if (QDF_IS_STATUS_ERROR(status)) {
		wma_err("Injection TX vdev start failed: %d", status);
		goto err_delete;
	}
	msleep(150);

	/* ---------- 3. PEER CREATE (self-peer → fw vdev+0xc) ---------- */
	qdf_mem_zero(&pcreate, sizeof(pcreate));
	pcreate.peer_addr = inj_mac;
	pcreate.peer_type = WMI_PEER_TYPE_DEFAULT;
	pcreate.vdev_id   = vid;

	status = wmi_unified_peer_create_send(wma->wmi_handle, &pcreate);
	if (QDF_IS_STATUS_ERROR(status)) {
		wma_err("Injection TX vdev peer create failed: %d", status);
		goto err_stop;
	}
	msleep(100);

	/*
	 * Skip VDEV_UP.  For STA vdevs, firmware's wlan_vdev_up
	 * asserts unless a BSS peer (the AP) exists — we only have
	 * a self-peer.  The mgmt TX handler only needs the vdev in
	 * STARTED state with a valid peer at vdev+0xc.
	 */

	g_inj_tx_vdev.vdev_id          = vid;
	g_inj_tx_vdev.monitor_vdev_id  = mon_vdev_id;
	g_inj_tx_vdev.chanfreq         = chanfreq;
	qdf_mem_copy(g_inj_tx_vdev.mac_addr, inj_mac, QDF_MAC_ADDR_SIZE);
	smp_store_release(&g_inj_tx_vdev.created, true);
	*out_vdev_id = vid;
	if (out_mac)
		qdf_mem_copy(out_mac, inj_mac, QDF_MAC_ADDR_SIZE);

	mutex_unlock(&g_inj_tx_vdev_lock);

	wma_info("Injection TX helper vdev created: vdev_id=%u mac=%pM freq=%u type=STA",
		 vid, inj_mac, chanfreq);
	return QDF_STATUS_SUCCESS;

err_stop:
	wmi_unified_vdev_stop_send(wma->wmi_handle, vid);
	msleep(100);
err_delete:
	wmi_unified_vdev_delete_send(wma->wmi_handle, vid);
	msleep(100);
	smp_store_release(&g_inj_tx_vdev_id, 0xFF);
	mutex_unlock(&g_inj_tx_vdev_lock);
	return status;
}

/**
 * wma_injection_destroy_tx_vdev() - Tear down the hidden injection TX vdev
 * @wma: WMA handle
 *
 * Late-path teardown (called from deinit_injection_queue / wma_close).
 * WMI may already be stopped, so failures are tolerated.
 */
static void wma_injection_destroy_tx_vdev_locked(tp_wma_handle wma)
{
	if (!g_inj_tx_vdev.created || !wma || !wma->wmi_handle)
		return;

	/*
	 * Proper teardown order (reverse of create):
	 *   PEER_DELETE → VDEV_STOP → VDEV_DELETE
	 * Each step needs a sleep so firmware finishes processing
	 * before the next command arrives.  Without this, a
	 * subsequent VDEV_CREATE for the same slot races with the
	 * pending DELETE and firmware asserts.
	 */

	/* 1. PEER_DELETE */
	wmi_unified_peer_delete_send(wma->wmi_handle,
				     g_inj_tx_vdev.mac_addr,
				     g_inj_tx_vdev.vdev_id);
	msleep(100);

	/* 2. VDEV_STOP (we did VDEV_START during create) */
	wmi_unified_vdev_stop_send(wma->wmi_handle,
				   g_inj_tx_vdev.vdev_id);
	msleep(100);

	/* 3. VDEV_DELETE */
	wmi_unified_vdev_delete_send(wma->wmi_handle,
				     g_inj_tx_vdev.vdev_id);
	msleep(100);

	wma_info("Injection TX helper vdev destroyed: vdev_id=%u",
		 g_inj_tx_vdev.vdev_id);
	smp_store_release(&g_inj_tx_vdev.created, false);
	smp_store_release(&g_inj_tx_vdev_id, 0xFF);
	qdf_mem_zero(&g_inj_tx_vdev, sizeof(g_inj_tx_vdev));
}

static void wma_injection_destroy_tx_vdev(tp_wma_handle wma)
{
	if (!smp_load_acquire(&g_inj_tx_vdev.created))
		return;

	mutex_lock(&g_inj_tx_vdev_lock);
	wma_injection_destroy_tx_vdev_locked(wma);
	mutex_unlock(&g_inj_tx_vdev_lock);
}

void wma_injection_clear_helper_vdev_state(void)
{
	if (!smp_load_acquire(&g_inj_tx_vdev.created) &&
	    smp_load_acquire(&g_inj_tx_vdev_id) == 0xFF)
		return;

	mutex_lock(&g_inj_tx_vdev_lock);
	if (g_inj_tx_vdev.created || g_inj_tx_vdev_id != 0xFF) {
		wma_info("SSR: clearing injection helper vdev_id=%u host state",
			 g_inj_tx_vdev.vdev_id);
		smp_store_release(&g_inj_tx_vdev.created, false);
		smp_store_release(&g_inj_tx_vdev_id, 0xFF);
		qdf_mem_zero(&g_inj_tx_vdev, sizeof(g_inj_tx_vdev));
	}
	mutex_unlock(&g_inj_tx_vdev_lock);
}

bool wma_injection_is_helper_vdev_id(uint8_t vdev_id)
{
	return smp_load_acquire(&g_inj_tx_vdev_id) == (int)vdev_id;
}

void wma_injection_set_match_helper_sa(bool enable)
{
	WRITE_ONCE(g_inj_match_helper_sa, enable);
}

bool wma_injection_get_match_helper_sa(void)
{
	return READ_ONCE(g_inj_match_helper_sa);
}

void wma_injection_record_fw_status_ex(uint32_t desc_id,
				       uint32_t raw_status,
				       uint32_t norm_status)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;

	if (!ctx->is_initialized || !g_wma_injection_queue_lock_created)
		return;

	qdf_spin_lock_bh(&ctx->queue_lock);
	ctx->stats.last_fw_status = raw_status;
	if (raw_status != WMI_MGMT_TX_COMP_TYPE_COMPLETE_OK &&
	    raw_status != WMI_MGMT_TX_COMP_TYPE_COMPLETE_NO_ACK &&
	    raw_status != WMI_MGMT_TX_COMP_TYPE_INSPECT) {
		ctx->stats.last_err_fw_status = raw_status;
		ctx->stats.last_err_desc_id = desc_id;
		ctx->stats.last_err_status_code = norm_status;
	}
	qdf_spin_unlock_bh(&ctx->queue_lock);
}

void wma_injection_record_fw_status(uint32_t raw_status)
{
	wma_injection_record_fw_status_ex(0, raw_status, raw_status);
}

/**
 * wma_injection_pre_stop_cleanup() - Destroy injection helper vdev before
 *                                     monitor mode stop
 * @wma_handle: WMA handle
 *
 * Must be called while WMI is still alive, BEFORE the driver sends
 * VDEV_STOP / VDEV_DELETE for the monitor vdev.  The firmware asserts
 * in dispatch_wlan_pdev_cmds if an orphaned STA helper vdev is still
 * present when the monitor vdev is torn down.
 *
 * Proper teardown order (reverse of create):
 *   PEER_DELETE → VDEV_STOP → VDEV_DELETE
 * with msleep() gaps so the firmware can process each command.
 */
void wma_injection_pre_stop_cleanup(tp_wma_handle wma_handle)
{
	if (!smp_load_acquire(&g_inj_tx_vdev.created))
		return;

	if (!wma_handle) {
		wma_err("Invalid WMA handle for pre-stop cleanup");
		return;
	}

	mutex_lock(&g_inj_tx_vdev_lock);

	if (!g_inj_tx_vdev.created) {
		mutex_unlock(&g_inj_tx_vdev_lock);
		return;
	}

	if (!wma_handle->wmi_handle) {
		/* WMI already gone – just clear host state */
		wma_warn("WMI down, clearing injection vdev state only");
		smp_store_release(&g_inj_tx_vdev.created, false);
		smp_store_release(&g_inj_tx_vdev_id, 0xFF);
		qdf_mem_zero(&g_inj_tx_vdev, sizeof(g_inj_tx_vdev));
		mutex_unlock(&g_inj_tx_vdev_lock);
		return;
	}

	wma_info("Pre-stop cleanup: destroying injection helper vdev_id=%u",
		 g_inj_tx_vdev.vdev_id);

	/* 1. PEER_DELETE */
	wmi_unified_peer_delete_send(wma_handle->wmi_handle,
				     g_inj_tx_vdev.mac_addr,
				     g_inj_tx_vdev.vdev_id);
	msleep(100);

	/* 2. VDEV_STOP (we did VDEV_START during create) */
	wmi_unified_vdev_stop_send(wma_handle->wmi_handle,
				   g_inj_tx_vdev.vdev_id);
	msleep(100);

	/* 3. VDEV_DELETE */
	wmi_unified_vdev_delete_send(wma_handle->wmi_handle,
				     g_inj_tx_vdev.vdev_id);
	msleep(100);

	wma_info("Pre-stop cleanup: injection helper vdev destroyed: vdev_id=%u",
		 g_inj_tx_vdev.vdev_id);
	smp_store_release(&g_inj_tx_vdev.created, false);
	smp_store_release(&g_inj_tx_vdev_id, 0xFF);
	qdf_mem_zero(&g_inj_tx_vdev, sizeof(g_inj_tx_vdev));

	mutex_unlock(&g_inj_tx_vdev_lock);
}

static bool
wma_injection_debug_cache_reserve(struct inject_frame_req *req,
				  uint8_t fc_type,
				  uint8_t fc_subtype,
				  uint16_t chanfreq,
				  qdf_nbuf_t tx_buf,
				  uint32_t *out_desc_id)
{
	struct wma_injection_debug_info *entry;
	uint32_t i;
	uint32_t slot;
	uint8_t start_slot;
	uint8_t gen;
	uint32_t desc_id;
	bool reserved = false;

	if (!req || !req->frame_data || !out_desc_id)
		return false;

	*out_desc_id = 0;

	qdf_spin_lock_bh(&g_wma_injection_debug_cache_lock);
	start_slot = g_wma_inj_next_slot;

	for (i = 0; i < WMA_INJECTION_DEBUG_CACHE_SIZE; i++) {
		slot = (start_slot + i) % WMA_INJECTION_DEBUG_CACHE_SIZE;
		entry = &g_wma_injection_debug_cache[slot];
		if (!entry->valid && !entry->tx_buf) {
			gen = g_wma_inj_slot_gen[slot] & 0x0F;
			g_wma_inj_slot_gen[slot] = (uint8_t)((gen + 1) & 0x0F);
			desc_id = WMA_INJECTION_DESC_ID_BASE |
				  ((uint32_t)gen << 8) | slot;
			g_wma_inj_next_slot =
				(uint8_t)((slot + 1) % WMA_INJECTION_DEBUG_CACHE_SIZE);

			entry->desc_id = desc_id;
			entry->frame_len = req->frame_len;
			entry->chanfreq = chanfreq;
			entry->fc_type = fc_type;
			entry->fc_subtype = fc_subtype;
			entry->tx_buf = tx_buf;
			entry->submit_ts = qdf_get_log_timestamp();
			qdf_mem_zero(entry->addr1, sizeof(entry->addr1));
			qdf_mem_zero(entry->addr2, sizeof(entry->addr2));
			qdf_mem_zero(entry->addr3, sizeof(entry->addr3));

			if (req->frame_len >= 24) {
				qdf_mem_copy(entry->addr1, &req->frame_data[4],
					     QDF_MAC_ADDR_SIZE);
				qdf_mem_copy(entry->addr2, &req->frame_data[10],
					     QDF_MAC_ADDR_SIZE);
				qdf_mem_copy(entry->addr3, &req->frame_data[16],
					     QDF_MAC_ADDR_SIZE);
			}

			if (tx_buf)
				qdf_atomic_inc(&g_wma_injection_ctx.inflight_count);

			entry->valid = true;
			*out_desc_id = desc_id;
			reserved = true;
			break;
		}
	}

	qdf_spin_unlock_bh(&g_wma_injection_debug_cache_lock);

	return reserved;
}

static bool
wma_injection_debug_cache_take(uint32_t desc_id,
			       struct wma_injection_debug_info *out,
			       qdf_nbuf_t *out_buf)
{
	struct wma_injection_debug_info *entry;
	uint32_t slot;
	bool found = false;

	*out_buf = NULL;
	if (!desc_id)
		return false;

	slot = desc_id % WMA_INJECTION_DEBUG_CACHE_SIZE;
	entry = &g_wma_injection_debug_cache[slot];

	qdf_spin_lock_bh(&g_wma_injection_debug_cache_lock);
	if (entry->valid && entry->desc_id == desc_id) {
		qdf_mem_copy(out, entry, sizeof(*out));
		if (entry->tx_buf) {
			*out_buf = entry->tx_buf;
			entry->tx_buf = NULL;
		}
		entry->valid = false;
		found = true;
	}
	qdf_spin_unlock_bh(&g_wma_injection_debug_cache_lock);

	return found;
}

/**
 * wma_injection_queue_node_alloc() - Allocate injection queue node
 * @req: Frame injection request
 * @vdev_id: VDEV ID
 *
 * Return: Allocated node or NULL on failure
 */
static struct wma_injection_queue_node *
wma_injection_queue_node_alloc(struct inject_frame_req *req, uint8_t vdev_id)
{
	struct wma_injection_queue_node *node;
	uint8_t *frame_copy;

	if (!req || !req->frame_data || req->frame_len == 0) {
		wma_err("Invalid injection request parameters");
		return NULL;
	}

	if (req->frame_len > WMA_FRAME_INJECT_MAX_FRAME_SIZE) {
		wma_err("Frame size %u exceeds maximum %u",
			req->frame_len, WMA_FRAME_INJECT_MAX_FRAME_SIZE);
		return NULL;
	}

	node = qdf_mem_malloc(sizeof(*node));
	if (!node) {
		wma_err("Failed to allocate injection queue node");
		return NULL;
	}

	/* Allocate and copy frame data */
	frame_copy = qdf_mem_malloc(req->frame_len);
	if (!frame_copy) {
		wma_err("Failed to allocate frame data buffer");
		qdf_mem_free(node);
		return NULL;
	}

	qdf_mem_copy(frame_copy, req->frame_data, req->frame_len);

	/* Initialize node */
	qdf_mem_zero(node, sizeof(*node));
	node->req.frame_len = req->frame_len;
	node->req.frame_data = frame_copy;
	node->req.tx_flags = req->tx_flags;
	node->req.retry_count = req->retry_count;
	node->req.tx_rate = req->tx_rate;
	node->req.timestamp = req->timestamp;
	node->req.session_id = req->session_id;
	node->timestamp = qdf_get_log_timestamp();
	node->vdev_id = vdev_id;

	return node;
}

/**
 * wma_injection_queue_node_free() - Free injection queue node
 * @node: Node to free
 */
static void wma_injection_queue_node_free(struct wma_injection_queue_node *node)
{
	if (!node)
		return;

	if (node->req.frame_data) {
		qdf_mem_free(node->req.frame_data);
		node->req.frame_data = NULL;
	}

	qdf_mem_free(node);
}

/**
 * wma_check_traffic_coordination() - Check if injection can proceed with current traffic
 * @wma_handle: WMA handle
 * @vdev_id: VDEV ID for the frame
 *
 * This function checks if frame injection should be deferred due to high
 * priority traffic or resource constraints in the WMA layer.
 *
 * Return: true if injection can proceed, false if should be deferred
 */
static bool wma_check_traffic_coordination(tp_wma_handle wma_handle, uint8_t vdev_id)
{
	struct wma_txrx_node *iface;

	if (!wma_handle || vdev_id >= wma_handle->max_bssid) {
		wma_err("Invalid parameters: wma_handle=%pK, vdev_id=%u",
			wma_handle, vdev_id);
		return false;
	}

	iface = &wma_handle->interfaces[vdev_id];

	/* Check if interface is in a state that allows injection */
	if (!iface->vdev) {
		wma_debug("Interface %u not active, deferring injection", vdev_id);
		return false;
	}

	/* Check if there's high priority management traffic pending */
	if (iface->roaming_in_progress) {
		wma_debug("High priority operation in progress on vdev %u, deferring injection",
			  vdev_id);
		return false;
	}

	/* Check system-wide resource constraints */
	if (wma_handle->wmi_ready == false) {
		wma_debug("WMI not ready, deferring injection");
		return false;
	}

	/* Check if firmware is overloaded (simple heuristic) */
	if (wma_handle->wmi_handle) {
		uint32_t pending_cmds = wmi_get_pending_cmds(wma_handle->wmi_handle);
		const uint32_t max_pending_threshold = 512;

		if (pending_cmds > max_pending_threshold) {
			wma_debug("Firmware overloaded (%u pending commands), deferring injection",
				  pending_cmds);
			return false;
		}
	}

	return true;
}

/**
 * wma_apply_injection_backpressure() - Apply backpressure when queue is congested
 * @ctx: Injection queue context
 *
 * This function implements backpressure mechanisms when the injection queue
 * becomes congested, including adaptive processing delays and queue throttling.
 *
 * Return: Recommended delay in milliseconds before next processing cycle
 */
static uint32_t wma_apply_injection_backpressure(struct wma_injection_queue_ctx *ctx)
{
	uint32_t queue_size;
	uint32_t max_queue_size;
	uint32_t queue_utilization;
	uint32_t delay_ms = 0;

	if (!ctx || !ctx->is_initialized) {
		return 0;
	}

	qdf_spin_lock_bh(&ctx->queue_lock);
	queue_size = ctx->queue_size;
	max_queue_size = ctx->max_queue_size;
	qdf_spin_unlock_bh(&ctx->queue_lock);

	if (!max_queue_size)
		return 0;

	/* Calculate queue utilization percentage */
	queue_utilization = (queue_size * 100) / max_queue_size;

	/* Apply adaptive backpressure based on queue utilization */
	if (queue_utilization > 95) {
		/* Queue nearly full - significant backpressure */
		delay_ms = 10;
	} else if (queue_utilization > 85) {
		/* Queue getting full - moderate backpressure */
		delay_ms = 2;
	}

	return delay_ms;
}

static QDF_STATUS wma_process_injection_queue_internal(tp_wma_handle wma_handle,
						       uint32_t *out_deferred)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;
	struct wma_injection_queue_node *node;
	qdf_list_node_t *list_node;
	QDF_STATUS status;
	uint64_t current_time;
	uint32_t processed_count = 0;
	uint32_t deferred_count = 0;
	const uint32_t max_process_per_cycle = 64;
	bool queue_was_empty;

	if (out_deferred)
		*out_deferred = 0;

	if (!wma_handle) {
		wma_err("Invalid WMA handle");
		return QDF_STATUS_E_INVAL;
	}

	if (!ctx->is_initialized) {
		wma_debug("Injection queue not initialized");
		return QDF_STATUS_E_AGAIN;
	}

	qdf_spin_lock_bh(&ctx->queue_lock);
	queue_was_empty = qdf_list_empty(&ctx->queue);
	qdf_spin_unlock_bh(&ctx->queue_lock);

	if (queue_was_empty)
		return QDF_STATUS_SUCCESS;

	/* Process frames from queue with traffic coordination */
	while (processed_count < max_process_per_cycle) {
		qdf_spin_lock_bh(&ctx->queue_lock);

		if (qdf_list_empty(&ctx->queue)) {
			qdf_spin_unlock_bh(&ctx->queue_lock);
			break;
		}

		/* Peek at the front node to check VDEV before removing */
		status = qdf_list_peek_front(&ctx->queue, &list_node);
		if (QDF_IS_STATUS_ERROR(status)) {
			qdf_spin_unlock_bh(&ctx->queue_lock);
			wma_err("Failed to peek at queue front: %d", status);
			break;
		}

		node = qdf_container_of(list_node, struct wma_injection_queue_node, node);

		/* Check traffic coordination before processing */
		if (!wma_check_traffic_coordination(wma_handle, node->vdev_id)) {
			qdf_spin_unlock_bh(&ctx->queue_lock);
			deferred_count++;
			wma_debug("Deferring injection due to traffic coordination (vdev_id=%u)",
				  node->vdev_id);
			break;
		}

		/* Remove the node from queue */
		status = qdf_list_remove_front(&ctx->queue, &list_node);
		if (QDF_IS_STATUS_ERROR(status)) {
			qdf_spin_unlock_bh(&ctx->queue_lock);
			wma_err("Failed to remove node from queue: %d", status);
			break;
		}

		ctx->queue_size--;

		/* Update queue time statistics (convert 19.2 MHz ticks to usecs) */
		current_time = qdf_get_log_timestamp();
		if (current_time > node->timestamp)
			ctx->stats.total_queue_time +=
				qdf_log_timestamp_to_usecs(current_time -
							   node->timestamp);
		qdf_spin_unlock_bh(&ctx->queue_lock);

		/* Send frame to firmware */
		status = wma_send_injection_frame_to_fw(wma_handle, &node->req, node->vdev_id);
		qdf_spin_lock_bh(&ctx->queue_lock);
		if (QDF_IS_STATUS_SUCCESS(status)) {
			ctx->stats.frames_processed++;
		} else {
			ctx->stats.frames_dropped++;
		}
		qdf_spin_unlock_bh(&ctx->queue_lock);
		if (QDF_IS_STATUS_ERROR(status))
			wma_err("Failed to send injection frame to firmware: %d", status);

		processed_count++;

		/* Free the node */
		wma_injection_queue_node_free(node);
	}

	if (out_deferred)
		*out_deferred = deferred_count;

	wma_debug("Injection queue processing cycle complete: processed=%u, deferred=%u",
		  processed_count, deferred_count);

	return QDF_STATUS_SUCCESS;
}

/**
 * wma_process_injection_queue() - Process injection queue with traffic coordination
 * @wma_handle: WMA handle
 *
 * This function processes the injection queue while coordinating with existing
 * WMA traffic scheduling and applying backpressure when needed.
 *
 * Return: QDF_STATUS_SUCCESS on success, error code on failure
 */
QDF_STATUS wma_process_injection_queue(tp_wma_handle wma_handle)
{
	return wma_process_injection_queue_internal(wma_handle, NULL);
}

/**
 * wma_process_injection_queue_work() - Work function to process injection queue
 * @arg: Work argument (not used)
 *
 * This function processes queued frame injection requests in FIFO order
 * with traffic coordination and backpressure handling.
 */
static void wma_process_injection_queue_work(void *arg)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;
	tp_wma_handle wma_handle;
	QDF_STATUS status;
	uint32_t backpressure_delay;
	uint32_t deferred_count = 0;
	bool queue_has_frames;

	if (!ctx->is_initialized) {
		wma_debug("Injection queue not initialized");
		return;
	}

	/* Get WMA handle for processing */
	wma_handle = cds_get_context(QDF_MODULE_ID_WMA);
	if (!wma_handle) {
		wma_err("Failed to get WMA handle");
		return;
	}

	/* Process the queue */
	status = wma_process_injection_queue_internal(wma_handle, &deferred_count);
	if (QDF_IS_STATUS_ERROR(status)) {
		wma_err("Failed to process injection queue: %d", status);
	}

	/* Check if there are more frames to process */
	qdf_spin_lock_bh(&ctx->queue_lock);
	queue_has_frames = !qdf_list_empty(&ctx->queue);
	qdf_spin_unlock_bh(&ctx->queue_lock);

	if (queue_has_frames && ctx->is_initialized) {
		/* Apply backpressure if queue is congested */
		backpressure_delay = wma_apply_injection_backpressure(ctx);

		if (deferred_count > 0 && backpressure_delay == 0)
			backpressure_delay = WMA_FRAME_INJECT_QUEUE_TIMEOUT_MS;

		if (backpressure_delay > 0) {
			qdf_delayed_work_start(&ctx->delayed_work, backpressure_delay);
		} else {
			/* Schedule immediate work for next processing cycle */
			qdf_sched_work(0, &ctx->queue_work);
		}
	}
}

/**
 * wma_process_injection_queue_delayed_work() - Delayed work callback for backpressure
 * @context: Context (not used)
 *
 * This function is called when delayed work is triggered for backpressure handling.
 * It simply schedules the regular work item to continue processing.
 */
static void wma_process_injection_queue_delayed_work(void *context)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;

	if (!ctx->is_initialized)
		return;

	qdf_sched_work(0, &ctx->queue_work);
}

/**
 * wma_injection_reaper_work_cb() - Periodic reaper for stale injection nbufs
 * @context: Unused
 *
 * The firmware never sends TX-completion events for frames sent on the hidden
 * STA helper vdev because the per-vdev completion callback pointer is NULL in
 * FW context (see wal_local_frame_mgmt_tx_completion / FUN_b013dd78).  Left
 * unchecked the DMA-mapped nbufs accumulate, eventually triggering an SMMU
 * translation fault and a firmware crash.
 *
 * This worker runs every WMA_INJECTION_REAPER_INTERVAL_MS (3 s), scans the
 * debug cache, and frees any entry whose submit_ts is older than
 * WMA_INJECTION_NBUF_TIMEOUT_US (2 s).
 */
static void wma_injection_reaper_work_cb(void *context)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;
	uint64_t now_ts, age_us;
	uint32_t reaped = 0;
	int i;

	if (!ctx->is_initialized)
		return;

	now_ts = qdf_get_log_timestamp();

	for (i = 0; i < WMA_INJECTION_DEBUG_CACHE_SIZE; i++) {
		struct wma_injection_debug_info *e =
			&g_wma_injection_debug_cache[i];

		qdf_spin_lock_bh(&g_wma_injection_debug_cache_lock);

		if (!e->valid || !e->tx_buf || !e->submit_ts ||
		    now_ts <= e->submit_ts) {
			qdf_spin_unlock_bh(&g_wma_injection_debug_cache_lock);
			continue;
		}

		/* qdf_get_log_timestamp() ticks at 19.2 MHz on QTI SoCs;
		 * convert delta to microseconds.
		 */
		age_us = qdf_log_timestamp_to_usecs(now_ts - e->submit_ts);

		if (age_us < WMA_INJECTION_NBUF_TIMEOUT_US) {
			qdf_spin_unlock_bh(&g_wma_injection_debug_cache_lock);
			continue;
		}

		{
			qdf_nbuf_t stale_buf = e->tx_buf;
			uint32_t stale_desc_id = e->desc_id;
			uint8_t stale_fc_type = e->fc_type;
			uint8_t stale_fc_subtype = e->fc_subtype;

			e->tx_buf = NULL;
			e->valid = false;
			qdf_spin_unlock_bh(&g_wma_injection_debug_cache_lock);

			wma_debug("Reaper: freeing stale desc_id=%u age=%llu us fc=0x%02x/0x%02x",
				  stale_desc_id, age_us, stale_fc_type,
				  stale_fc_subtype);

			wma_injection_unmap_tx_buf(stale_buf);
			qdf_nbuf_free(stale_buf);
			qdf_atomic_dec(&g_wma_injection_ctx.inflight_count);
			reaped++;
		}
	}

	if (reaped)
		wma_info("Reaper: freed %u stale injection nbufs, inflight now %d",
			 reaped,
			 qdf_atomic_read(&g_wma_injection_ctx.inflight_count));

	/* Re-arm the periodic timer */
	if (ctx->is_initialized && ctx->reaper_started)
		qdf_delayed_work_start(&ctx->reaper_work,
				       WMA_INJECTION_REAPER_INTERVAL_MS);
}

QDF_STATUS wma_init_injection_queue(tp_wma_handle wma_handle)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;
	QDF_STATUS status;

	if (!wma_handle) {
		wma_err("Invalid WMA handle");
		return QDF_STATUS_E_INVAL;
	}

	if (ctx->is_initialized) {
		wma_debug("Injection queue already initialized");
		return QDF_STATUS_SUCCESS;
	}

	wma_debug("Initializing WMA injection queue");

	/* Initialize queue */
	qdf_list_create(&ctx->queue, WMA_FRAME_INJECT_MAX_QUEUE_SIZE);

	/* Initialize queue lock */
	if (!g_wma_injection_queue_lock_created) {
		qdf_spinlock_create(&ctx->queue_lock);
		g_wma_injection_queue_lock_created = true;
	}

	/* Initialize lock protecting the injection debug/completion cache.
	 * Created once and kept alive for the life of the module -- see
	 * comment at the lock's declaration for why it is never destroyed
	 * in wma_deinit_injection_queue().
	 */
	if (!g_wma_injection_debug_cache_lock_created) {
		qdf_spinlock_create(&g_wma_injection_debug_cache_lock);
		g_wma_injection_debug_cache_lock_created = true;
	}

	/* Initialize lock protecting desc_id allocation (also create-once /
	 * never-destroyed -- see comment at its declaration).
	 */
	if (!g_wma_injection_desc_id_lock_created) {
		qdf_spinlock_create(&g_wma_injection_desc_id_lock);
		g_wma_injection_desc_id_lock_created = true;
	}

	/* Initialize work item */
	qdf_create_work(0, &ctx->queue_work, wma_process_injection_queue_work, NULL);

	/* Initialize delayed work item for backpressure */
	status = qdf_delayed_work_create(&ctx->delayed_work,
					 wma_process_injection_queue_delayed_work, NULL);
	if (QDF_IS_STATUS_ERROR(status)) {
		wma_err("Failed to create delayed work: %d", status);
		qdf_cancel_work(&ctx->queue_work);
		qdf_list_destroy(&ctx->queue);
		return status;
	}

	/* Initialize nbuf-leak reaper timer */
	status = qdf_delayed_work_create(&ctx->reaper_work,
					 wma_injection_reaper_work_cb, NULL);
	if (QDF_IS_STATUS_ERROR(status)) {
		wma_err("Failed to create reaper work: %d", status);
		qdf_delayed_work_destroy(&ctx->delayed_work);
		qdf_cancel_work(&ctx->queue_work);
		qdf_list_destroy(&ctx->queue);
		return status;
	}

	/* Initialize context */
	ctx->queue_size = 0;
	ctx->max_queue_size = WMA_FRAME_INJECT_MAX_QUEUE_SIZE;
	qdf_mem_zero(&ctx->stats, sizeof(ctx->stats));
	qdf_atomic_init(&ctx->inflight_count);
	qdf_atomic_set(&ctx->inflight_count, 0);
	ctx->reaper_started = false;
	ctx->is_initialized = true;

	wma_info("WMA injection queue initialized successfully (max_size=%u)",
		 ctx->max_queue_size);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wma_deinit_injection_queue(tp_wma_handle wma_handle)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;
	struct wma_injection_queue_node *node;
	qdf_list_node_t *list_node;
	QDF_STATUS status;
	uint32_t dropped_count = 0;

	if (!wma_handle) {
		wma_err("Invalid WMA handle");
		return QDF_STATUS_E_INVAL;
	}

	if (!ctx->is_initialized) {
		wma_debug("Injection queue not initialized");
		return QDF_STATUS_SUCCESS;
	}

	wma_debug("Deinitializing WMA injection queue");

	/* Mark as uninitialized */
	ctx->is_initialized = false;
	ctx->reaper_started = false;

	/* Cancel any pending work */
	qdf_cancel_work(&ctx->queue_work);
	qdf_flush_work(&ctx->queue_work);

	/* Cancel and destroy delayed work */
	qdf_delayed_work_stop_sync(&ctx->delayed_work);
	qdf_delayed_work_destroy(&ctx->delayed_work);

	/* Stop and destroy reaper timer */
	qdf_delayed_work_stop_sync(&ctx->reaper_work);
	qdf_delayed_work_destroy(&ctx->reaper_work);

	/* Destroy hidden injection TX vdev if present */
	wma_injection_destroy_tx_vdev(wma_handle);

	/* Clear the queue and free all nodes */
	qdf_spin_lock_bh(&ctx->queue_lock);

	while (!qdf_list_empty(&ctx->queue)) {
		status = qdf_list_remove_front(&ctx->queue, &list_node);
		if (QDF_IS_STATUS_ERROR(status)) {
			wma_err("Failed to remove node during cleanup: %d", status);
			break;
		}

		node = qdf_container_of(list_node, struct wma_injection_queue_node, node);
		wma_injection_queue_node_free(node);
		dropped_count++;
	}

	ctx->queue_size = 0;
	/* Update statistics */
	ctx->stats.frames_dropped += dropped_count;
	qdf_spin_unlock_bh(&ctx->queue_lock);

	/* Destroy queue and lock */
	qdf_list_destroy(&ctx->queue);

	wma_info("WMA injection queue deinitialized (dropped %u pending frames)",
		 dropped_count);

	/*
	 * Flush any in-flight nbufs still tracked in the debug cache.
	 * These are frames submitted to firmware whose completions never
	 * arrived before the queue was torn down. By this point the reaper
	 * and delayed work have been stopped synchronously above, but the
	 * WMI completion callback is driven independently by firmware
	 * events and is not guaranteed to be quiesced here, so this sweep
	 * still takes the debug cache lock to avoid racing a late
	 * completion callback on the same entries.
	 */
	{
		uint32_t i;
		uint32_t nbuf_leaked = 0;

		for (i = 0; i < WMA_INJECTION_DEBUG_CACHE_SIZE; i++) {
			struct wma_injection_debug_info *e =
				&g_wma_injection_debug_cache[i];
			qdf_nbuf_t leaked_buf = NULL;

			qdf_spin_lock_bh(&g_wma_injection_debug_cache_lock);
			if (e->tx_buf) {
				leaked_buf = e->tx_buf;
				e->tx_buf = NULL;
			}
			e->valid = false;
			qdf_spin_unlock_bh(&g_wma_injection_debug_cache_lock);

			if (leaked_buf) {
				wma_injection_unmap_tx_buf(leaked_buf);
				qdf_nbuf_free(leaked_buf);
				qdf_atomic_dec(&ctx->inflight_count);
				nbuf_leaked++;
			}
		}
		qdf_atomic_set(&ctx->inflight_count, 0);
		if (nbuf_leaked)
			wma_warn("Freed %u leaked injection nbufs during deinit",
				 nbuf_leaked);
	}

	/*
	 * g_wma_injection_debug_cache_lock is intentionally NOT destroyed
	 * here -- see the comment at its declaration. It stays valid so a
	 * completion callback that races with this deinit (or arrives after
	 * it, e.g. a stale firmware event during SSR recovery) can safely
	 * take it, find is_initialized false or the entry already invalid,
	 * and return without touching freed memory or a destroyed lock.
	 */

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wma_queue_injection_frame(tp_wma_handle wma_handle,
				     struct inject_frame_req *req,
				     uint8_t vdev_id)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;
	struct wma_injection_queue_node *node;
	QDF_STATUS status;
	uint32_t qsize;
	uint32_t qmax;
	bool start_reaper = false;

	if (!wma_handle || !req) {
		wma_err("Invalid parameters: wma_handle=%pK, req=%pK",
			wma_handle, req);
		return QDF_STATUS_E_INVAL;
	}

	if (!ctx->is_initialized) {
		wma_err("Injection queue not initialized");
		return QDF_STATUS_E_AGAIN;
	}

	/* Validate frame parameters */
	if (!req->frame_data || req->frame_len == 0 ||
	    req->frame_len > WMA_FRAME_INJECT_MAX_FRAME_SIZE) {
		wma_err("Invalid frame parameters: data=%pK, len=%u",
			req->frame_data, req->frame_len);
		return QDF_STATUS_E_INVAL;
	}

	/* Check queue overflow */
	qdf_spin_lock_bh(&ctx->queue_lock);

	if (ctx->queue_size >= ctx->max_queue_size) {
		qsize = ctx->queue_size;
		qmax = ctx->max_queue_size;
		ctx->stats.queue_overflows++;
		ctx->stats.frames_dropped++;
		qdf_spin_unlock_bh(&ctx->queue_lock);
		wma_err("Injection queue overflow (size=%u, max=%u)",
			qsize, qmax);
		return QDF_STATUS_E_RESOURCES;
	}

	qdf_spin_unlock_bh(&ctx->queue_lock);

	/*
	 * Inflight backpressure: if too many nbufs are waiting for FW
	 * completions that will never arrive, reject early to avoid
	 * exhausting DMA-mapped memory and triggering an SMMU fault.
	 * The reaper timer will gradually free the stale entries.
	 */
	{
		int inflight = qdf_atomic_read(&ctx->inflight_count);

		if (inflight >= WMA_INJECTION_INFLIGHT_HIGH) {
			uint32_t dropped;

			qdf_spin_lock_bh(&ctx->queue_lock);
			ctx->stats.frames_dropped++;
			dropped = ctx->stats.frames_dropped;
			qdf_spin_unlock_bh(&ctx->queue_lock);
			if (dropped % 100 == 1)
				wma_warn("Injection backpressure: inflight=%d >= %d, dropping frame",
					 inflight, WMA_INJECTION_INFLIGHT_HIGH);
			return QDF_STATUS_E_RESOURCES;
		}
	}

	/* Allocate and initialize queue node */
	node = wma_injection_queue_node_alloc(req, vdev_id);
	if (!node) {
		qdf_spin_lock_bh(&ctx->queue_lock);
		ctx->stats.frames_dropped++;
		qdf_spin_unlock_bh(&ctx->queue_lock);
		wma_err("Failed to allocate injection queue node");
		return QDF_STATUS_E_NOMEM;
	}

	/* Add to queue */
	qdf_spin_lock_bh(&ctx->queue_lock);

	if (!ctx->is_initialized) {
		qdf_spin_unlock_bh(&ctx->queue_lock);
		wma_injection_queue_node_free(node);
		return QDF_STATUS_E_AGAIN;
	}

	if (ctx->queue_size >= ctx->max_queue_size) {
		qsize = ctx->queue_size;
		qmax = ctx->max_queue_size;
		ctx->stats.queue_overflows++;
		ctx->stats.frames_dropped++;
		qdf_spin_unlock_bh(&ctx->queue_lock);
		wma_injection_queue_node_free(node);
		wma_err("Injection queue overflow (size=%u, max=%u)",
			qsize, qmax);
		return QDF_STATUS_E_RESOURCES;
	}

	status = qdf_list_insert_back(&ctx->queue, &node->node);
	if (QDF_IS_STATUS_ERROR(status)) {
		ctx->stats.frames_dropped++;
		qdf_spin_unlock_bh(&ctx->queue_lock);
		wma_injection_queue_node_free(node);
		wma_err("Failed to add node to queue: %d", status);
		return status;
	}

	ctx->queue_size++;
	qsize = ctx->queue_size;
	ctx->stats.frames_queued++;

	/* Update maximum queue depth */
	if (ctx->queue_size > ctx->stats.max_queue_depth) {
		ctx->stats.max_queue_depth = ctx->queue_size;
	}

	if (!ctx->reaper_started) {
		ctx->reaper_started = true;
		start_reaper = true;
	}

	qdf_spin_unlock_bh(&ctx->queue_lock);

	/* Arm the reaper lazily on first injected frame enqueue */
	if (start_reaper)
		qdf_delayed_work_start(&ctx->reaper_work,
				       WMA_INJECTION_REAPER_INTERVAL_MS);

	/* Schedule queue processing work */
	qdf_sched_work(0, &ctx->queue_work);

	wma_debug("Queued injection frame: len=%u, vdev_id=%u, queue_size=%u",
		  req->frame_len, vdev_id, qsize);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wma_get_injection_queue_stats(tp_wma_handle wma_handle,
					 struct wma_injection_queue_stats *stats)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;

	if (!wma_handle || !stats) {
		wma_err("Invalid parameters: wma_handle=%pK, stats=%pK",
			wma_handle, stats);
		return QDF_STATUS_E_INVAL;
	}

	if (!ctx->is_initialized) {
		wma_err("Injection queue not initialized");
		return QDF_STATUS_E_AGAIN;
	}

	qdf_spin_lock_bh(&ctx->queue_lock);
	qdf_mem_copy(stats, &ctx->stats, sizeof(*stats));
	qdf_spin_unlock_bh(&ctx->queue_lock);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wma_reset_injection_queue_stats(tp_wma_handle wma_handle)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;

	if (!wma_handle) {
		wma_err("Invalid WMA handle");
		return QDF_STATUS_E_INVAL;
	}

	if (!ctx->is_initialized) {
		wma_err("Injection queue not initialized");
		return QDF_STATUS_E_AGAIN;
	}

	qdf_spin_lock_bh(&ctx->queue_lock);
	qdf_mem_zero(&ctx->stats, sizeof(ctx->stats));
	qdf_spin_unlock_bh(&ctx->queue_lock);

	wma_info("Injection queue statistics reset");

	return QDF_STATUS_SUCCESS;
}

uint32_t wma_get_injection_queue_size(tp_wma_handle wma_handle)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;
	uint32_t queue_size;

	if (!wma_handle || !ctx->is_initialized) {
		return 0;
	}

	qdf_spin_lock_bh(&ctx->queue_lock);
	queue_size = ctx->queue_size;
	qdf_spin_unlock_bh(&ctx->queue_lock);

	return queue_size;
}

bool wma_is_injection_queue_empty(tp_wma_handle wma_handle)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;
	bool is_empty;

	if (!wma_handle || !ctx->is_initialized) {
		return true;
	}

	qdf_spin_lock_bh(&ctx->queue_lock);
	is_empty = qdf_list_empty(&ctx->queue);
	qdf_spin_unlock_bh(&ctx->queue_lock);

	return is_empty;
}

QDF_STATUS wma_flush_injection_queue(tp_wma_handle wma_handle)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;
	struct wma_injection_queue_node *node;
	qdf_list_node_t *list_node;
	QDF_STATUS status;
	uint32_t flushed_count = 0;

	if (!wma_handle) {
		wma_err("Invalid WMA handle");
		return QDF_STATUS_E_INVAL;
	}

	if (!ctx->is_initialized) {
		wma_err("Injection queue not initialized");
		return QDF_STATUS_E_AGAIN;
	}

	wma_debug("Flushing injection queue");

	/* Cancel any pending work */
	qdf_cancel_work(&ctx->queue_work);
	qdf_flush_work(&ctx->queue_work);
	qdf_delayed_work_stop_sync(&ctx->delayed_work);

	/* Flush all queued frames */
	qdf_spin_lock_bh(&ctx->queue_lock);

	while (!qdf_list_empty(&ctx->queue)) {
		status = qdf_list_remove_front(&ctx->queue, &list_node);
		if (QDF_IS_STATUS_ERROR(status)) {
			wma_err("Failed to remove node during flush: %d", status);
			break;
		}

		node = qdf_container_of(list_node, struct wma_injection_queue_node, node);
		wma_injection_queue_node_free(node);
		flushed_count++;
	}

	ctx->queue_size = 0;
	ctx->stats.frames_dropped += flushed_count;

	qdf_spin_unlock_bh(&ctx->queue_lock);

	wma_info("Flushed %u frames from injection queue", flushed_count);

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wma_send_injection_frame_to_fw(tp_wma_handle wma_handle,
					  struct inject_frame_req *req,
					  uint8_t vdev_id)
{
	struct wmi_mgmt_params mgmt_params;
	QDF_STATUS status;
	qdf_nbuf_t wmi_buf;
	uint8_t *frame_data;
	struct cdp_soc_t *soc;
	void *qdf_ctx;
	int ret;
	uint16_t tx_chanfreq = 0;
	uint8_t helper_vdev_id = vdev_id;
	uint8_t helper_mac[QDF_MAC_ADDR_SIZE];
	uint32_t desc_id = 0;
	uint8_t fc0 = 0;
	uint8_t fc_type = 0;
	uint8_t fc_subtype = 0;
	bool is_bcast_da = false;
	bool is_beacon = false;
	bool wmi_mgmt_service;
	bool wmi_tx_attempted = false;
	bool wmi_tx_ok = false;
	bool nbuf_reclaimed = false;
	bool is_probe_req = false;
	bool monitor_vdev = false;

	if (!wma_handle || !req || !req->frame_data) {
		wma_err("Invalid parameters: wma_handle=%pK, req=%pK",
			wma_handle, req);
		return QDF_STATUS_E_INVAL;
	}

	if (!g_wma_injection_ctx.is_initialized ||
	    !g_wma_injection_debug_cache_lock_created ||
	    !g_wma_injection_desc_id_lock_created) {
		wma_debug("Injection queue not initialized");
		return QDF_STATUS_E_AGAIN;
	}

	wma_inj_info_rl("Injection patch tag: monitor_sta_vdev_tx_v7");

	if (req->frame_len == 0 || req->frame_len > WMA_FRAME_INJECT_MAX_FRAME_SIZE) {
		wma_err("Invalid frame length: %u", req->frame_len);
		return QDF_STATUS_E_INVAL;
	}

	if (!wma_handle->wmi_handle) {
		wma_err("Invalid WMI handle in injection path");
		return QDF_STATUS_E_INVAL;
	}

	if (vdev_id >= wma_handle->max_bssid) {
		wma_err("Invalid injection vdev_id %u (max %u)",
			vdev_id, wma_handle->max_bssid);
		return QDF_STATUS_E_INVAL;
	}

	if (!wma_handle->interfaces[vdev_id].vdev) {
		wma_err("Injection vdev %u is not active", vdev_id);
		return QDF_STATUS_E_AGAIN;
	}

	if (wma_handle->interfaces[vdev_id].mhz)
		tx_chanfreq = wma_handle->interfaces[vdev_id].mhz;

	if (req->frame_len)
		fc0 = req->frame_data[0];

	fc_type = fc0 & 0x0c;
	fc_subtype = fc0 & 0xf0;
	is_probe_req = (fc_type == 0x00 && fc_subtype == 0x40);
	is_beacon = (fc_type == 0x00 && fc_subtype == 0x80);
	if (req->frame_len >= 10) {
		uint8_t *da = &req->frame_data[4];

		if (da[0] == 0xff && da[1] == 0xff && da[2] == 0xff &&
		    da[3] == 0xff && da[4] == 0xff && da[5] == 0xff)
			is_bcast_da = true;
	}

	qdf_ctx = cds_get_context(QDF_MODULE_ID_QDF_DEVICE);
	if (!qdf_ctx) {
		wma_err("qdf_ctx is NULL in injection path");
		return QDF_STATUS_E_INVAL;
	}

	monitor_vdev =
		(wma_handle->interfaces[vdev_id].type == WMI_VDEV_TYPE_MONITOR);
	if (monitor_vdev && !tx_chanfreq) {
		wma_err("Injection monitor vdev %u has zero channel frequency; dropping frame",
			vdev_id);
		return QDF_STATUS_E_INVAL;
	}

	/* Allocate WMI buffer for the frame */
	wmi_buf = qdf_nbuf_alloc(NULL, req->frame_len, 0, 0, false);
	if (!wmi_buf) {
		wma_err("Failed to allocate WMI buffer for injection frame");
		return QDF_STATUS_E_NOMEM;
	}

	/* Copy frame data to WMI buffer */
	frame_data = qdf_nbuf_put_tail(wmi_buf, req->frame_len);
	if (!frame_data) {
		wma_err("Failed to get buffer space for frame data");
		qdf_nbuf_free(wmi_buf);
		return QDF_STATUS_E_NOMEM;
	}

	qdf_mem_copy(frame_data, req->frame_data, req->frame_len);

	/* Initialize WMI management parameters for injection */
	qdf_mem_zero(&mgmt_params, sizeof(mgmt_params));
	mgmt_params.tx_frame = wmi_buf;
	mgmt_params.frm_len = req->frame_len;
	mgmt_params.vdev_id = vdev_id;
	/*
	 * Use ACK-completion tx type for injection consistently. Several
	 * firmware builds are stricter with probe-request tx_type handling and
	 * are less likely to discard when sent with ACK-completion semantics.
	 */
	mgmt_params.tx_type = GENERIC_NODOWLOAD_ACK_COMP_INDEX;
	/*
	 * Align with regular host management TX behavior:
	 * probe request uses chanfreq=0 while action/auth/probe-rsp can carry
	 * an explicit channel.
	 */
	mgmt_params.chanfreq = is_probe_req ? 0 : tx_chanfreq;
	/*
	 * For monitor vdev probe injection, prefer explicit channel in command
	 * so firmware can bind probe request tx to the current monitor channel.
	 */
	if (monitor_vdev && is_probe_req && tx_chanfreq)
		mgmt_params.chanfreq = tx_chanfreq;
	mgmt_params.pdata = frame_data; /* Management frame bytes for command payload */
	mgmt_params.macaddr = NULL; /* No specific MAC address */
	mgmt_params.qdf_ctx = qdf_ctx;
	mgmt_params.tx_params_valid = false; /* Use default TX parameters */
	mgmt_params.use_6mbps = 0; /* Use rate from injection request if specified */

	/* Set transmission rate if specified in injection request */
	if (req->tx_rate != 0) {
		mgmt_params.tx_param.mcs_mask = req->tx_rate;
		mgmt_params.tx_params_valid = true;
	}

	wma_inj_info_rl("Injection TX config: vdev=%u iface_type=%u iface_subtype=%u vdev_active=%u chanfreq=%u",
			vdev_id,
			wma_handle->interfaces[vdev_id].type,
			wma_handle->interfaces[vdev_id].sub_type,
			wma_handle->interfaces[vdev_id].vdev_active ? 1 : 0,
			mgmt_params.chanfreq);

	wmi_mgmt_service = wmi_service_enabled(wma_handle->wmi_handle,
					       wmi_service_mgmt_tx_wmi);
	if (monitor_vdev && !wmi_mgmt_service)
		wma_inj_warn_rl("Injection monitor vdev: mgmt_tx_wmi service bit is 0, but WMI TX will still be attempted");

	if (monitor_vdev) {
		/*
		 * FW _wlan_send_mgmt_to_host rejects MONITOR vdevs (falls
		 * to a beacon-only path -> DISCARD). Route through a helper
		 * STA vdev instead, which the FW accepts for mgmt TX.
		 */
		status = wma_injection_ensure_tx_vdev(wma_handle,
						     vdev_id, tx_chanfreq,
						     &helper_vdev_id,
						     helper_mac);
		if (QDF_IS_STATUS_ERROR(status)) {
			wma_err_rl("Failed to create injection TX helper vdev: %d",
				   status);
			qdf_nbuf_free(wmi_buf);
			return status;
		}
		mgmt_params.vdev_id = helper_vdev_id;
		wma_inj_warn_rl("Injection monitor: using helper STA vdev %u for TX (monitor vdev %u)",
				helper_vdev_id, vdev_id);

		/*
		 * Probe-request broadcast SA override for A/B isolation:
		 * match_helper_sa=true  -> helper STA MAC (inj_mac)
		 * match_helper_sa=false -> legacy monitor vdev 0 MAC
		 */
		if (is_probe_req && is_bcast_da && req->frame_len >= 24) {
			uint8_t *target_sa;

			if (wma_injection_get_match_helper_sa())
				target_sa = helper_mac;
			else
				target_sa = wlan_vdev_mlme_get_macaddr(
					wma_handle->interfaces[vdev_id].vdev);

			if (target_sa &&
			    qdf_mem_cmp(frame_data + 10, target_sa,
					QDF_MAC_ADDR_SIZE) != 0) {
				wma_inj_warn_rl("Injection probe-req SA override %pM -> %pM on vdev %u (match_helper=%u)",
						frame_data + 10, target_sa,
						helper_vdev_id,
						wma_injection_get_match_helper_sa() ? 1 : 0);
				qdf_mem_copy(frame_data + 10, target_sa,
					     QDF_MAC_ADDR_SIZE);
				qdf_mem_copy(req->frame_data + 10, target_sa,
					     QDF_MAC_ADDR_SIZE);
			}
		}
	}

	/*
	 * Reserve a free 1:1 debug cache slot and matching desc_id atomically.
	 * Never overwrite or unmap/free an active in-flight slot.
	 */
	if (!wma_injection_debug_cache_reserve(req, fc_type, fc_subtype,
					       mgmt_params.chanfreq, wmi_buf,
					       &desc_id)) {
		qdf_spin_lock_bh(&g_wma_injection_ctx.queue_lock);
		g_wma_injection_ctx.stats.cache_busy++;
		g_wma_injection_ctx.stats.frames_dropped++;
		qdf_spin_unlock_bh(&g_wma_injection_ctx.queue_lock);
		wma_err_rl("Injection debug cache full (256 in-flight); dropping frame");
		qdf_nbuf_free(wmi_buf);
		return QDF_STATUS_E_RESOURCES;
	}
	mgmt_params.desc_id = desc_id;

	if (is_probe_req) {
		if (req->frame_len >= 24)
			wma_inj_info_rl("Injection probe: desc_id=%u vdev=%u len=%u chan=%u addr1=%pM addr2=%pM addr3=%pM",
					mgmt_params.desc_id, mgmt_params.vdev_id,
					req->frame_len, mgmt_params.chanfreq,
					&req->frame_data[4], &req->frame_data[10],
					&req->frame_data[16]);
		else
			wma_inj_info_rl("Injection probe: desc_id=%u vdev=%u len=%u chan=%u",
					mgmt_params.desc_id, mgmt_params.vdev_id,
					req->frame_len, mgmt_params.chanfreq);
	} else if (is_beacon) {
		if (req->frame_len >= 24)
			wma_inj_info_rl("Injection beacon: desc_id=%u vdev=%u len=%u chan=%u addr1=%pM addr2=%pM addr3=%pM",
					mgmt_params.desc_id, mgmt_params.vdev_id,
					req->frame_len, mgmt_params.chanfreq,
					&req->frame_data[4], &req->frame_data[10],
					&req->frame_data[16]);
		else
			wma_inj_info_rl("Injection beacon: desc_id=%u vdev=%u len=%u chan=%u",
					mgmt_params.desc_id, mgmt_params.vdev_id,
					req->frame_len, mgmt_params.chanfreq);
	} else {
		wma_inj_info_rl("Injection mgmt: desc_id=%u vdev=%u len=%u fc_type=0x%02x fc_subtype=0x%02x chan=%u",
				mgmt_params.desc_id, mgmt_params.vdev_id,
				req->frame_len, fc_type, fc_subtype,
				mgmt_params.chanfreq);
	}

	/* Attempt WMI management TX path. */
	wmi_tx_attempted = true;
	wma_inj_info_rl("Injection using WMI mgmt tx path (vdev_id=%u)",
			mgmt_params.vdev_id);
	status = wmi_mgmt_unified_cmd_send(wma_handle->wmi_handle, &mgmt_params);
	if (!QDF_IS_STATUS_ERROR(status)) {
		wmi_tx_ok = true;
	} else {
		{
			uint32_t slot = mgmt_params.desc_id %
					WMA_INJECTION_DEBUG_CACHE_SIZE;
			struct wma_injection_debug_info *e =
				&g_wma_injection_debug_cache[slot];

			qdf_spin_lock_bh(&g_wma_injection_debug_cache_lock);
			if (e->valid && e->desc_id == mgmt_params.desc_id &&
			    e->tx_buf == wmi_buf) {
				e->tx_buf = NULL;
				e->valid = false;
				nbuf_reclaimed = true;
			}
			qdf_spin_unlock_bh(&g_wma_injection_debug_cache_lock);
		}
		if (nbuf_reclaimed)
			qdf_atomic_dec(&g_wma_injection_ctx.inflight_count);
		wma_warn("WMI management TX command failed: %d (service=%u monitor=%u)",
			 status, wmi_mgmt_service ? 1 : 0, monitor_vdev ? 1 : 0);
	}

	if (!wmi_tx_ok) {
		if (monitor_vdev) {
			wma_warn("Injection monitor vdev: dropping frame after WMI TX failure to avoid legacy FW assert");
			if (nbuf_reclaimed)
				qdf_nbuf_free(wmi_buf);
			return status;
		}

		if (!nbuf_reclaimed)
			return status;

		/* Fallback to legacy data path if WMI TX is unavailable or failed. */
		wma_inj_warn_rl("Injection using legacy cdp_mgmt_send_ext fallback (wmi_mgmt_service=%u)",
				wmi_mgmt_service ? 1 : 0);

		/* Try legacy CDP management send path */
		soc = cds_get_context(QDF_MODULE_ID_SOC);
		if (!soc) {
			wma_err("Failed to get CDP SOC context");
			qdf_nbuf_free(wmi_buf);
			return QDF_STATUS_E_FAILURE;
		}

		/* Set frame control information for legacy path */
		QDF_NBUF_CB_MGMT_TXRX_DESC_ID(wmi_buf) = mgmt_params.desc_id;

		ret = cdp_mgmt_send_ext(soc, mgmt_params.vdev_id, wmi_buf,
					mgmt_params.tx_type,
					mgmt_params.use_6mbps,
					mgmt_params.chanfreq);
		if (ret == -EINVAL)
			wma_warn("Legacy management TX got -EINVAL (desc alloc or tx pool reject)");
		status = qdf_status_from_os_return(ret);

		if (QDF_IS_STATUS_ERROR(status)) {
			wma_err("Legacy management TX failed: %d (wmi_attempted=%u)",
				status, wmi_tx_attempted ? 1 : 0);
			/* wmi_buf has either been consumed or freed at this point. */
			return status;
		}
	}

	return QDF_STATUS_SUCCESS;
}

QDF_STATUS wma_handle_injection_fw_response(tp_wma_handle wma_handle,
					     uint32_t desc_id,
					     uint32_t status)
{
	struct wma_injection_queue_ctx *ctx = &g_wma_injection_ctx;
	struct wma_injection_debug_info dbg_info;
	qdf_nbuf_t buf = NULL;
	bool found;
	const char *status_str;

	if (!wma_handle) {
		wma_err("Invalid WMA handle");
		return QDF_STATUS_E_INVAL;
	}

	if (!ctx->is_initialized ||
	    !g_wma_injection_debug_cache_lock_created ||
	    !g_wma_injection_queue_lock_created) {
		wma_debug("Injection queue not initialized, ignoring response");
		return QDF_STATUS_SUCCESS;
	}

	/*
	 * Map firmware completion status to dedicated, non-overlapping counters:
	 *   COMPLETE_OK      -> fw_ok      (transmitted & ACKed / completed)
	 *   COMPLETE_NO_ACK  -> fw_no_ack  (transmitted, no ACK received)
	 *   DISCARD          -> fw_discard (dropped/discarded by FW)
	 *   default/UNKNOWN  -> fw_errors  (unexpected FW completion status)
	 * frames_dropped counts pre-completion drops only, and frames_processed
	 * (sysfs "sent") is incremented once on successful FW submit.
	 */
	switch (status) {
	case WMI_MGMT_TX_COMP_TYPE_COMPLETE_OK:
		status_str = "SUCCESS";
		qdf_spin_lock_bh(&ctx->queue_lock);
		ctx->stats.fw_ok++;
		qdf_spin_unlock_bh(&ctx->queue_lock);
		break;
	case WMI_MGMT_TX_COMP_TYPE_DISCARD:
		status_str = "DISCARDED";
		qdf_spin_lock_bh(&ctx->queue_lock);
		ctx->stats.fw_discard++;
		qdf_spin_unlock_bh(&ctx->queue_lock);
		break;
	case WMI_MGMT_TX_COMP_TYPE_COMPLETE_NO_ACK:
		status_str = "NO_ACK";
		qdf_spin_lock_bh(&ctx->queue_lock);
		ctx->stats.fw_no_ack++;
		qdf_spin_unlock_bh(&ctx->queue_lock);
		break;
	case WMI_MGMT_TX_COMP_TYPE_INSPECT:
		status_str = "INSPECT";
		break;
	default:
		status_str = "UNKNOWN";
		qdf_spin_lock_bh(&ctx->queue_lock);
		ctx->stats.fw_errors++;
		qdf_spin_unlock_bh(&ctx->queue_lock);
		break;
	}

	found = wma_injection_debug_cache_take(desc_id, &dbg_info, &buf);
	if (found) {
		if (status == WMI_MGMT_TX_COMP_TYPE_COMPLETE_OK) {
			wma_inj_info_rl("Injection completion: desc_id=%u status=OK len=%u fc_type=0x%02x fc_subtype=0x%02x chanfreq=%u",
					desc_id, dbg_info.frame_len,
					dbg_info.fc_type, dbg_info.fc_subtype,
					dbg_info.chanfreq);
		} else {
			wma_err_rl("Injection completion: desc_id=%u status=%s(%u) len=%u fc_type=0x%02x fc_subtype=0x%02x chanfreq=%u addr1=%pM addr2=%pM addr3=%pM",
				   desc_id, status_str, status,
				   dbg_info.frame_len,
				   dbg_info.fc_type, dbg_info.fc_subtype,
				   dbg_info.chanfreq, dbg_info.addr1,
				   dbg_info.addr2, dbg_info.addr3);
		}

		/*
		 * Release the nbuf that was DMA-mapped by send_mgmt_cmd_tlv
		 * (LL path).  On HL the unmap is a no-op but the free is
		 * still required. Take the pointer and clear it under the
		 * debug-cache lock (serializing against the reaper work and
		 * deinit so the same nbuf can never be freed twice), then do
		 * the actual unmap/free after unlocking so this WMI-event
		 * callback never holds the spinlock across DMA unmap + free.
		 */
		if (buf) {
			wma_injection_unmap_tx_buf(buf);
			qdf_nbuf_free(buf);
			qdf_atomic_dec(&g_wma_injection_ctx.inflight_count);
		}
	} else {
		if (status != WMI_MGMT_TX_COMP_TYPE_COMPLETE_OK) {
			wma_err_rl("Injection completion: desc_id=%u status=%s(%u)",
				   desc_id, status_str, status);
		}
	}

	return QDF_STATUS_SUCCESS;
}

#endif /* FEATURE_FRAME_INJECTION_SUPPORT */
