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
 * DOC: wlan_hdd_inject_security.c
 *
 * WLAN Host Device Driver Frame Injection Security Implementation
 */

#include "wlan_hdd_includes.h"
#include "wlan_hdd_frame_inject.h"
#include <linux/capability.h>
#include <linux/cred.h>
#include <linux/interrupt.h>
#include <linux/time.h>
#include <qdf_mem.h>
#include <qdf_trace.h>
#include <qdf_time.h>

#ifdef FEATURE_FRAME_INJECTION_SUPPORT

/* Logging macros for injection security */
#define hdd_security_debug(params...) \
	QDF_TRACE_DEBUG(QDF_MODULE_ID_HDD, params)
#define hdd_security_info(params...) \
	QDF_TRACE_INFO(QDF_MODULE_ID_HDD, params)
#define hdd_security_warn(params...) \
	QDF_TRACE_WARN(QDF_MODULE_ID_HDD, params)
#define hdd_security_err(params...) \
	QDF_TRACE_ERROR(QDF_MODULE_ID_HDD, params)

/* Default security configuration values */
#define HDD_INJECT_DEFAULT_ENABLED           true
#define HDD_INJECT_DEFAULT_MAX_RATE          HDD_FRAME_INJECT_DEFAULT_RATE_LIMIT
#define HDD_INJECT_DEFAULT_MAX_SIZE          HDD_FRAME_INJECT_MAX_SIZE
#define HDD_INJECT_DEFAULT_MAX_QUEUE         HDD_FRAME_INJECT_MAX_QUEUE_SIZE
#define HDD_INJECT_DEFAULT_RATE_WINDOW       HDD_FRAME_INJECT_RATE_WINDOW_MS
#define HDD_INJECT_DEFAULT_REQUIRE_MONITOR   true
#define HDD_INJECT_DEFAULT_LOG_LEVEL         3

/* Session tracking structure */
struct injection_session {
	uint32_t session_id;
	pid_t pid;
	uid_t uid;
	uint64_t start_time;
	uint32_t frame_count;
	qdf_list_node_t node;
};

/**
 * hdd_get_current_time_ms() - Get current time in milliseconds
 *
 * Return: Current time in milliseconds
 */
static uint64_t hdd_get_current_time_ms(void)
{
	return qdf_get_log_timestamp();
}

/**
 * hdd_init_injection_security_ctx() - Initialize security context
 * @security_ctx: Security context to initialize
 *
 * This function initializes the injection security context with
 * default values and creates necessary data structures.
 *
 * Return: QDF_STATUS_SUCCESS on success, error code on failure
 */
QDF_STATUS hdd_init_injection_security_ctx(struct injection_security_ctx *security_ctx)
{
	hdd_security_debug("Initializing injection security context");

	if (!security_ctx) {
		hdd_security_err("Security context is NULL");
		return QDF_STATUS_E_NULL_VALUE;
	}

	/* Initialize configuration with global settings */
	hdd_injection_get_global_config(&security_ctx->config);

	/* Initialize statistics */
	qdf_mem_zero(&security_ctx->stats, sizeof(security_ctx->stats));

	/* Initialize rate limiting */
	security_ctx->rate_limit_start_time = hdd_get_current_time_ms();
	security_ctx->current_rate_count = 0;
	security_ctx->last_injection_time = 0;

	/* Initialize session list */
	qdf_list_create(&security_ctx->active_sessions, 
			HDD_FRAME_INJECT_MAX_QUEUE_SIZE);

	/* Initialize session lock */
	qdf_spinlock_create(&security_ctx->session_lock);

	hdd_security_info("Injection security context initialized successfully");
	return QDF_STATUS_SUCCESS;
}

/**
 * hdd_deinit_injection_security_ctx() - Cleanup security context
 * @security_ctx: Security context to cleanup
 *
 * This function cleans up the injection security context and
 * frees all associated resources.
 *
 * Return: QDF_STATUS_SUCCESS on success, error code on failure
 */
QDF_STATUS hdd_deinit_injection_security_ctx(struct injection_security_ctx *security_ctx)
{
	struct injection_session *session;
	qdf_list_node_t *node, *next_node;
	QDF_STATUS status;

	hdd_security_debug("Cleaning up injection security context");

	if (!security_ctx) {
		hdd_security_err("Security context is NULL");
		return QDF_STATUS_E_NULL_VALUE;
	}

	/* Clean up active sessions */
	qdf_spin_lock_bh(&security_ctx->session_lock);
	
	status = qdf_list_peek_front(&security_ctx->active_sessions, &node);
	while (QDF_IS_STATUS_SUCCESS(status)) {
		session = qdf_container_of(node, struct injection_session, node);
		
		status = qdf_list_peek_next(&security_ctx->active_sessions, node, &next_node);
		
		qdf_list_remove_node(&security_ctx->active_sessions, node);
		qdf_mem_free(session);
		
		node = next_node;
	}
	
	qdf_spin_unlock_bh(&security_ctx->session_lock);

	/* Destroy session list and lock */
	qdf_list_destroy(&security_ctx->active_sessions);
	qdf_spinlock_destroy(&security_ctx->session_lock);

	/* Clear statistics */
	qdf_mem_zero(&security_ctx->stats, sizeof(security_ctx->stats));

	hdd_security_info("Injection security context cleaned up successfully");
	return QDF_STATUS_SUCCESS;
}

/**
 * hdd_check_injection_capability() - Check process capabilities
 * @task: Task structure (NULL for current task)
 *
 * This function checks if the calling process has the required
 * capabilities for frame injection operations.
 *
 * Return: QDF_STATUS_SUCCESS if authorized, error code otherwise
 */
QDF_STATUS hdd_check_injection_capability(struct task_struct *task)
{
	bool is_capable;

	hdd_security_debug("Checking injection capabilities");

	/* Check CAP_NET_RAW against current or specified task credentials */
	if (!task || task == current) {
		task = current;
		is_capable = capable(CAP_NET_RAW);
	} else {
		is_capable = has_capability(task, CAP_NET_RAW);
	}

	if (!is_capable) {
		hdd_security_warn("Process lacks CAP_NET_RAW capability (PID: %d, UID: %d)",
				  task->pid, from_kuid(&init_user_ns, task_uid(task)));
		return QDF_STATUS_E_PERM;
	}

	hdd_security_debug("Process has required capabilities (PID: %d, UID: %d)",
			   task->pid, from_kuid(&init_user_ns, task_uid(task)));
	return QDF_STATUS_SUCCESS;
}

/**
 * hdd_find_injection_session_locked() - Find injection session by PID/UID
 * @security_ctx: Security context (session_lock must be held)
 * @pid: Calling process PID
 * @uid: Calling process UID
 *
 * Return: Pointer to session if found, NULL otherwise
 */
static struct injection_session *hdd_find_injection_session_locked(
	struct injection_security_ctx *security_ctx, pid_t pid, uid_t uid)
{
	struct injection_session *session;
	qdf_list_node_t *node;
	QDF_STATUS status;

	status = qdf_list_peek_front(&security_ctx->active_sessions, &node);
	while (QDF_IS_STATUS_SUCCESS(status)) {
		session = qdf_container_of(node, struct injection_session, node);

		if (session->pid == pid && session->uid == uid)
			return session;

		status = qdf_list_peek_next(&security_ctx->active_sessions,
					    node, &node);
	}

	return NULL;
}

/**
 * hdd_apply_injection_rate_limit() - Apply rate limiting
 * @adapter: HDD adapter
 *
 * This function applies rate limiting to frame injection requests
 * to prevent denial of service attacks.
 *
 * Return: QDF_STATUS_SUCCESS if allowed, error code if rate limited
 */
QDF_STATUS hdd_apply_injection_rate_limit(struct hdd_adapter *adapter)
{
	struct hdd_injection_ctx *injection_ctx;
	struct injection_security_ctx *security_ctx;
	struct injection_config global_cfg;
	uint64_t current_time;
	uint64_t elapsed_us;
	uint32_t max_rate;
	uint32_t window_ms;
	uint32_t rate_count;
	bool window_reset = false;
	bool limited = false;

	if (!adapter || !adapter->injection_ctx) {
		hdd_security_err("Invalid adapter or injection context");
		return QDF_STATUS_E_INVAL;
	}

	injection_ctx = adapter->injection_ctx;
	security_ctx = &injection_ctx->security_ctx;
	qdf_mem_zero(&global_cfg, sizeof(global_cfg));
	hdd_injection_get_global_config(&global_cfg);

	qdf_spin_lock_bh(&injection_ctx->queue_lock);

	current_time = hdd_get_current_time_ms();
	max_rate = global_cfg.max_frame_rate ?
		global_cfg.max_frame_rate : security_ctx->config.max_frame_rate;
	window_ms = global_cfg.rate_window_ms ?
		global_cfg.rate_window_ms : security_ctx->config.rate_window_ms;

	/* Check if we need to reset the rate limiting window */
	if (current_time < security_ctx->rate_limit_start_time) {
		window_reset = true;
	} else {
		elapsed_us = qdf_log_timestamp_to_usecs(
				current_time - security_ctx->rate_limit_start_time);
		if (elapsed_us >= (uint64_t)window_ms * 1000)
			window_reset = true;
	}

	if (window_reset) {
		security_ctx->rate_limit_start_time = current_time;
		security_ctx->current_rate_count = 0;
	}

	/* Check if rate limit is exceeded */
	if (security_ctx->current_rate_count >= max_rate) {
		security_ctx->stats.rate_limit_hits++;
		rate_count = security_ctx->current_rate_count;
		limited = true;
	} else {
		security_ctx->current_rate_count++;
		security_ctx->last_injection_time = current_time;
		rate_count = security_ctx->current_rate_count;
	}

	qdf_spin_unlock_bh(&injection_ctx->queue_lock);

	if (window_reset)
		hdd_security_debug("Rate limiting window reset");

	if (limited) {
		hdd_security_warn("Rate limit exceeded: %u >= %u (window: %u ms)",
				  rate_count, max_rate, window_ms);
		return QDF_STATUS_E_AGAIN;
	}

	hdd_security_debug("Rate limit check passed: count=%u/%u",
			   rate_count, max_rate);
	return QDF_STATUS_SUCCESS;
}

/**
 * hdd_log_injection_activity() - Log injection activity for audit
 * @adapter: HDD adapter
 * @req: Frame injection request
 *
 * This function logs frame injection activity for security
 * auditing and monitoring purposes.
 */
void hdd_log_injection_activity(struct hdd_adapter *adapter,
				struct inject_frame_req *req)
{
	struct hdd_injection_ctx *injection_ctx;
	struct injection_security_ctx *security_ctx;
	struct injection_session *session;
	struct injection_session *new_session = NULL;
	struct injection_session *evicted_session;
	qdf_list_node_t *evicted_node;
	QDF_STATUS status;
	uint64_t current_time;
	pid_t pid;
	uid_t uid;
	bool found = false;
	uint8_t log_level;

	if (!adapter || !adapter->injection_ctx || !req) {
		hdd_security_err("Invalid parameters for activity logging");
		return;
	}

	injection_ctx = adapter->injection_ctx;
	security_ctx = &injection_ctx->security_ctx;
	current_time = hdd_get_current_time_ms();
	pid = current->pid;
	uid = from_kuid(&init_user_ns, current_uid());

	/* Fast path: update existing session for (pid, uid) under session_lock */
	qdf_spin_lock_bh(&security_ctx->session_lock);
	session = hdd_find_injection_session_locked(security_ctx, pid, uid);
	if (session) {
		session->frame_count++;
		session->session_id = req->session_id;
		found = true;
	}
	qdf_spin_unlock_bh(&security_ctx->session_lock);

	/* Slow path: allocate outside lock, then insert with eviction at max */
	if (!found) {
		new_session = qdf_mem_malloc(sizeof(*new_session));
		if (new_session) {
			new_session->session_id = req->session_id;
			new_session->pid = pid;
			new_session->uid = uid;
			new_session->start_time = current_time;
			new_session->frame_count = 1;

			qdf_spin_lock_bh(&security_ctx->session_lock);
			session = hdd_find_injection_session_locked(security_ctx,
								    pid, uid);
			if (session) {
				session->frame_count++;
				session->session_id = req->session_id;
				qdf_spin_unlock_bh(&security_ctx->session_lock);
				qdf_mem_free(new_session);
			} else {
				while (qdf_list_size(&security_ctx->active_sessions) >=
				       HDD_FRAME_INJECT_MAX_QUEUE_SIZE) {
					status = qdf_list_remove_front(
						&security_ctx->active_sessions,
						&evicted_node);
					if (QDF_IS_STATUS_ERROR(status))
						break;
					evicted_session = qdf_container_of(
						evicted_node,
						struct injection_session, node);
					qdf_mem_free(evicted_session);
				}

				status = qdf_list_insert_back(
					&security_ctx->active_sessions,
					&new_session->node);
				qdf_spin_unlock_bh(&security_ctx->session_lock);

				if (QDF_IS_STATUS_ERROR(status)) {
					hdd_security_err("Failed to add session to list: %d",
							 status);
					qdf_mem_free(new_session);
				} else {
					hdd_security_debug("Created injection session %u (PID: %d, UID: %u)",
							   req->session_id, pid, uid);
				}
			}
		} else {
			hdd_security_err("Failed to allocate session memory");
		}
	}

	/*
	 * Update last_inject_time under queue_lock (never nested with
	 * session_lock). frames_submitted is incremented once in
	 * hdd_process_frame_injection() when the frame is queued.
	 */
	qdf_spin_lock_bh(&injection_ctx->queue_lock);
	security_ctx->stats.last_inject_time = current_time;
	log_level = hdd_injection_get_debug_level();
	qdf_spin_unlock_bh(&injection_ctx->queue_lock);

	/* Log injection activity based on configured log level */
	if (log_level >= 4) {
		hdd_security_info("Frame injection: session=%u, len=%u, flags=0x%x, PID=%d, UID=%u",
				  req->session_id, req->frame_len, req->tx_flags,
				  pid, uid);
	} else if (log_level >= 3) {
		hdd_security_debug("Frame injection: session=%u, len=%u",
				   req->session_id, req->frame_len);
	}
}

/**
 * hdd_validate_injection_permissions() - Validate injection permissions
 * @adapter: HDD adapter
 * @req: Frame injection request
 *
 * This function performs comprehensive permission validation for
 * frame injection requests including capability checks, mode validation,
 * and rate limiting.
 *
 * Return: QDF_STATUS_SUCCESS if authorized, error code otherwise
 */
QDF_STATUS hdd_validate_injection_permissions(struct hdd_adapter *adapter,
					      struct inject_frame_req *req)
{
	struct hdd_injection_ctx *injection_ctx;
	struct injection_security_ctx *security_ctx;
	struct injection_config global_cfg;
	QDF_STATUS status;
	bool injection_enabled;
	bool require_monitor_mode;

	hdd_security_debug("Validating injection permissions");

	if (!adapter || !adapter->injection_ctx || !req) {
		hdd_security_err("Invalid parameters for permission validation");
		return QDF_STATUS_E_INVAL;
	}

	injection_ctx = adapter->injection_ctx;
	security_ctx = &injection_ctx->security_ctx;
	qdf_mem_zero(&global_cfg, sizeof(global_cfg));
	hdd_injection_get_global_config(&global_cfg);

	qdf_spin_lock_bh(&injection_ctx->queue_lock);
	injection_enabled = security_ctx->config.injection_enabled &&
		global_cfg.injection_enabled;
	require_monitor_mode = global_cfg.require_monitor_mode;
	if (!injection_enabled)
		security_ctx->stats.permission_denials++;
	qdf_spin_unlock_bh(&injection_ctx->queue_lock);

	/* Check if injection is globally enabled */
	if (!injection_enabled) {
		hdd_security_warn("Frame injection is disabled");
		return QDF_STATUS_E_PERM;
	}

	/*
	 * Monitor TX may be executed from softirq context where user credentials
	 * are not meaningful. Keep capability enforcement in process context.
	 */
	if (!in_interrupt() && !in_softirq()) {
		status = hdd_check_injection_capability(NULL);
		if (QDF_IS_STATUS_ERROR(status)) {
			qdf_spin_lock_bh(&injection_ctx->queue_lock);
			security_ctx->stats.permission_denials++;
			qdf_spin_unlock_bh(&injection_ctx->queue_lock);
			hdd_security_warn("Capability check failed: %d", status);
			return status;
		}
	}

	/* Check monitor mode requirement */
	if (require_monitor_mode && !injection_ctx->is_monitor_mode) {
		qdf_spin_lock_bh(&injection_ctx->queue_lock);
		security_ctx->stats.permission_denials++;
		qdf_spin_unlock_bh(&injection_ctx->queue_lock);
		hdd_security_warn("Monitor mode required for injection");
		return QDF_STATUS_E_PERM;
	}

	/* Apply rate limiting */
	status = hdd_apply_injection_rate_limit(adapter);
	if (QDF_IS_STATUS_ERROR(status)) {
		hdd_security_warn("Rate limiting failed: %d", status);
		return status;
	}

	/* Log injection activity */
	hdd_log_injection_activity(adapter, req);

	hdd_security_debug("Injection permissions validated successfully");
	return QDF_STATUS_SUCCESS;
}

#endif /* FEATURE_FRAME_INJECTION_SUPPORT */
