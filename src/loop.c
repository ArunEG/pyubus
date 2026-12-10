/* pyubus._ubus: work queue filled by libubus callbacks, dispatch with the GIL, loop(). SPDX-License-Identifier: MIT */
#include "_ubus.h"

/* ------------------------------------------------------------------ */
/* Work queue (filled by libubus callbacks, no GIL)                    */
/* ------------------------------------------------------------------ */

void item_free(struct work_item *it)
{
	free(it->name);
	free(it->path);
	free(it->msg);
	free(it);
}

void queue_push(Connection *c, struct work_item *it)
{
	list_add_tail(&it->list, &c->queue);
	conn_wake(c);
}

/* Drop queued items of a listener / object / subscription being removed. */
void queue_purge(Connection *c, const void *owner)
{
	struct work_item *it, *tmp;

	list_for_each_entry_safe(it, tmp, &c->queue, list) {
		if ((void *)it->listener == owner || (void *)it->sobj == owner ||
		    (void *)it->sub == owner) {
			if (it->kind == ITEM_INVOKE && c->ctx && it->gen == c->gen) {
				lib_lock();
				ubus_complete_deferred_request(c->ctx, &it->dreq,
							       UBUS_STATUS_NOT_FOUND);
				lib_unlock();
			}
			list_del(&it->list);
			item_free(it);
		}
	}
}

void listener_cb(struct ubus_context *ctx, struct ubus_event_handler *ev,
			const char *type, struct blob_attr *msg)
{
	struct listener *l = container_of(ev, struct listener, ev);
	struct work_item *it = calloc(1, sizeof(*it));

	if (!it)
		return;
	it->kind = ITEM_EVENT;
	it->listener = l;
	it->gen = l->conn->gen;
	it->name = strdup(type ? type : "");
	it->msg = msg ? blob_memdup(msg) : NULL;
	if (!it->name || (msg && !it->msg)) {
		item_free(it);
		return;
	}
	queue_push(l->conn, it);
}

/* python3-ubus semantics: every declared argument present with the declared
 * type (UNSPEC matches any), and nothing else. */
static int check_policy(const struct ubus_method *m, struct blob_attr *msg)
{
	struct blob_attr *cur;
	size_t rem;
	int matched = 0;

	if (msg) {
		blob_for_each_attr(cur, msg, rem) {
			const char *name = blobmsg_name(cur);
			int i;

			for (i = 0; i < m->n_policy; i++) {
				if (!strcmp(name, m->policy[i].name)) {
					if (m->policy[i].type != BLOBMSG_TYPE_UNSPEC &&
					    (int)m->policy[i].type != blobmsg_type(cur))
						return 0;
					matched++;
					break;
				}
			}
			if (i == m->n_policy)
				return 0;
		}
	}
	return matched == m->n_policy;
}

int method_cb(struct ubus_context *ctx, struct ubus_object *obj,
		     struct ubus_request_data *req, const char *method,
		     struct blob_attr *msg)
{
	struct server_object *so = container_of(obj, struct server_object, obj);
	int idx;

	for (idx = 0; idx < obj->n_methods; idx++)
		if (!strcmp(obj->methods[idx].name, method))
			break;
	if (idx == obj->n_methods)
		return UBUS_STATUS_METHOD_NOT_FOUND;
	if (so->strict && !check_policy(&obj->methods[idx], msg))
		return UBUS_STATUS_INVALID_ARGUMENT;

	struct work_item *it = calloc(1, sizeof(*it));
	if (!it)
		return UBUS_STATUS_UNKNOWN_ERROR;
	it->kind = ITEM_INVOKE;
	it->sobj = so;
	it->method_idx = idx;
	it->gen = so->conn->gen;
	it->msg = msg ? blob_memdup(msg) : NULL;
	if (msg && !it->msg) {
		item_free(it);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	ubus_defer_request(ctx, req, &it->dreq);
	queue_push(so->conn, it);
	return UBUS_STATUS_OK;
}

void connection_lost_cb(struct ubus_context *ctx)
{
	/* noticed through ctx->sock.eof after each operation */
}

/* ------------------------------------------------------------------ */
/* Dispatch (GIL held)                                                 */
/* ------------------------------------------------------------------ */

static PyObject *handler_new(Connection *c, struct work_item *it)
{
	ResponseHandler *h = PyObject_GC_New(ResponseHandler, &ResponseHandlerType);
	if (!h)
		return NULL;
	Py_INCREF(c);
	h->conn = c;
	h->item = it;
	PyObject_GC_Track(h);
	return (PyObject *)h;
}

/* Report a callback exception; KeyboardInterrupt/SystemExit are kept in
 * *pending so loop() can re-raise them. */
struct pending_exc {
	PyObject *type, *value, *tb;
};

static void callback_error(PyObject *cb, struct pending_exc *pending)
{
	if (PyErr_ExceptionMatches(PyExc_Exception)) {
		PyErr_WriteUnraisable(cb);
	} else if (!pending->type) {
		PyErr_Fetch(&pending->type, &pending->value, &pending->tb);
	} else {
		PyErr_Clear();
	}
}

static int dispatch(Connection *c)
{
	LIST_HEAD(local);
	struct work_item *it, *tmp;
	struct pending_exc pending = { 0 };

	conn_lock(c);
	if (list_empty(&c->queue)) {
		conn_unlock(c);
		return 0;
	}
	list_splice_init(&c->queue, &local);
	list_for_each_entry(it, &local, list) {
		if (it->kind == ITEM_EVENT)
			it->callback = it->listener->callback;
		else if (it->kind == ITEM_NOTIFY)
			it->callback = it->sub->callback;
		else
			it->callback = PyTuple_GET_ITEM(it->sobj->callbacks, it->method_idx);
		Py_XINCREF(it->callback);
	}
	conn_unlock(c);

	list_for_each_entry_safe(it, tmp, &local, list) {
		list_del(&it->list);
		PyObject *data = message_to_dict(it->msg);
		PyObject *res = NULL;

		if (it->kind == ITEM_EVENT) {
			PyObject *name = data ? decode_str(it->name, strlen(it->name)) : NULL;
			if (name && it->callback)
				res = PyObject_CallFunctionObjArgs(it->callback, name, data, NULL);
			Py_XDECREF(name);
			if (!res)
				callback_error(it->callback, &pending);
			Py_XDECREF(res);
		} else if (it->kind == ITEM_NOTIFY) {
			PyObject *path = data ? decode_str(it->path, strlen(it->path)) : NULL;
			PyObject *type = path ? decode_str(it->name, strlen(it->name)) : NULL;
			if (type && it->callback)
				res = PyObject_CallFunctionObjArgs(it->callback, path, type, data, NULL);
			Py_XDECREF(path);
			Py_XDECREF(type);
			if (!res)
				callback_error(it->callback, &pending);
			Py_XDECREF(res);
		} else {
			int status = UBUS_STATUS_OK;
			PyObject *h = data ? handler_new(c, it) : NULL;

			if (h)
				res = PyObject_CallFunctionObjArgs(it->callback, h, data, NULL);
			if (h)
				((ResponseHandler *)h)->item = NULL;
			Py_XDECREF(h);
			if (!res) {
				status = UBUS_STATUS_UNKNOWN_ERROR;
				callback_error(it->callback, &pending);
			} else if (PyLong_CheckExact(res)) {
				long v = PyLong_AsLong(res);
				if (v >= 0 && v < __UBUS_STATUS_LAST)
					status = (int)v;
				PyErr_Clear();
			}
			Py_XDECREF(res);

			conn_lock(c);
			if (c->ctx && it->gen == c->gen) {
				lib_lock();
				ubus_complete_deferred_request(c->ctx, &it->dreq, status);
				lib_unlock();
			}
			conn_unlock(c);
		}
		Py_XDECREF(data);
		Py_XDECREF(it->callback);
		item_free(it);
	}

	if (pending.type) {
		PyErr_Restore(pending.type, pending.value, pending.tb);
		return -1;
	}
	return 0;
}

PyObject *Connection_loop(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "timeout", NULL };
	int timeout = -1, ret = 0;
	int64_t deadline;

	if (!c->ctx)
		return raise_not_connected();
	if (!PyArg_ParseTupleAndKeywords(args, kwds, "|i", kwlist, &timeout))
		return NULL;
	if (c->in_loop) {
		PyErr_SetString(PyExc_RuntimeError, "loop() is already running on this connection");
		return NULL;
	}
	c->in_loop = 1;
	deadline = now_ms() + (timeout > 0 ? timeout : 0);

	for (;;) {
		int wait, interrupted = 0, failed = 0;

		if (dispatch(c) < 0) {
			ret = -1;
			break;
		}
		if (c->stop) {
			c->stop = 0;
			break;
		}
		if (!c->ctx)
			break;
		if (timeout == 0) {
			wait = 0;
		} else if (timeout < 0) {
			wait = -1;
		} else {
			int64_t rem = deadline - now_ms();
			if (rem <= 0)
				break;
			wait = (int)rem;
		}
		if (c->lost && (wait < 0 || wait > RECONNECT_INTERVAL_MS))
			wait = RECONNECT_INTERVAL_MS;

		Py_BEGIN_ALLOW_THREADS
		struct pollfd p[2] = { { .fd = -1, .events = POLLIN }, { .fd = c->wake_fd, .events = POLLIN } };
		pthread_mutex_lock(&c->lock);
		if (c->ctx && !c->lost)
			p[0].fd = c->ctx->sock.fd;
		pthread_mutex_unlock(&c->lock);

		int r = poll(p, 2, wait);
		if (r < 0 && errno == EINTR)
			interrupted = 1;
		if (p[1].revents) {
			uint64_t v;
			if (read(c->wake_fd, &v, sizeof(v)) < 0) {
				/* EAGAIN: someone else drained it */
			}
		}
		pthread_mutex_lock(&c->lock);
		if (c->ctx) {
			if (c->lost) {
				if (!c->auto_reconnect || conn_reconnect(c) != UBUS_STATUS_OK)
					failed = !c->auto_reconnect;
			} else if (r > 0 && p[0].revents) {
				lib_lock();
				ubus_handle_event(c->ctx);
				lib_unlock();
				note_eof(c);
				if (c->lost && c->auto_reconnect)
					conn_reconnect(c);
				failed = c->lost && !c->auto_reconnect;
			}
		}
		pthread_mutex_unlock(&c->lock);
		Py_END_ALLOW_THREADS

		if (interrupted && PyErr_CheckSignals() < 0) {
			ret = -1;
			break;
		}
		if (failed) {
			raise_status(UBUS_STATUS_CONNECTION_FAILED, "Connection to ubus lost");
			ret = -1;
			break;
		}
		if (timeout == 0) {
			ret = dispatch(c);
			break;
		}
	}
	c->in_loop = 0;
	if (ret < 0)
		return NULL;
	Py_RETURN_NONE;
}
