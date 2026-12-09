/*
 * pyubus._ubus - native libubus bindings for Python.
 *
 * Locking: each Connection owns one libubus context guarded by a recursive
 * mutex. libubus also shares state between all contexts of a process (the
 * message buffer it builds requests and replies in, uloop timers), so every
 * libubus call additionally runs under one process-wide lock, taken after the
 * connection's. call() only holds it to send and to read incoming messages,
 * not while it waits, so another connection in the same process can answer.
 * A thread never blocks on either lock while holding the GIL, and libubus
 * callbacks never run Python: events and method invocations are copied into a
 * queue and dispatched by loop() with the GIL held, outside the locks.
 *
 * SPDX-License-Identifier: MIT
 */
#define _GNU_SOURCE
#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <libubox/blobmsg.h>
#include <libubox/list.h>
#include <libubus.h>

#ifndef UBUS_UNIX_SOCKET
#define UBUS_UNIX_SOCKET "/var/run/ubus/ubus.sock"
#endif

#define DEFAULT_TIMEOUT_MS 30000
#define RECONNECT_INTERVAL_MS 1000

static PyObject *UbusError;
static PyObject *UbusConnectionError;
static PyObject *UbusTimeoutError;
static PyObject *UbusNotFoundError;
static PyObject *UbusMethodNotFoundError;
static PyObject *UbusInvalidArgumentError;
static PyObject *UbusPermissionError;

static PyTypeObject ConnectionType;
static PyTypeObject ResponseHandlerType;

/* One blob_buf per thread for outgoing messages; reused across calls. */
static __thread struct blob_buf tls_buf;

/* ------------------------------------------------------------------ */
/* Structures                                                          */
/* ------------------------------------------------------------------ */

typedef struct Connection Connection;

struct listener {
	struct ubus_event_handler ev;
	struct list_head list;
	Connection *conn;
	char *pattern;
	PyObject *callback;
};

struct server_object {
	struct ubus_object obj;
	struct ubus_object_type type;
	struct list_head list;
	Connection *conn;
	char *name;
	struct ubus_method *methods;
	PyObject *callbacks; /* tuple, same order as methods */
	int strict;
};

enum { ITEM_EVENT, ITEM_INVOKE };

struct work_item {
	struct list_head list;
	int kind;
	unsigned int gen;
	struct listener *listener;    /* ITEM_EVENT */
	struct server_object *sobj;   /* ITEM_INVOKE */
	int method_idx;
	struct ubus_request_data dreq;
	char *name;                   /* event name */
	struct blob_attr *msg;
	PyObject *callback;           /* resolved at dispatch time */
};

struct Connection {
	PyObject_HEAD
	struct ubus_context *ctx;
	pthread_mutex_t lock;
	char *socket_path;
	int timeout_ms;
	int auto_reconnect;
	volatile int lost;
	volatile unsigned int gen;
	unsigned int cache_gen;
	int wake_fd;
	volatile int stop;
	int in_loop;
	PyObject *id_cache;
	struct list_head queue;
	struct list_head listeners;
	struct list_head sobjs;
	PyObject *weakreflist;
};

typedef struct {
	PyObject_HEAD
	Connection *conn;
	struct work_item *item;
} ResponseHandler;

struct blob_vec {
	struct blob_attr **v;
	char **names;
	int n, cap, oom;
};

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Lock without ever blocking while holding the GIL. */
static void conn_lock(Connection *c)
{
	if (pthread_mutex_trylock(&c->lock) == 0)
		return;
	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	Py_END_ALLOW_THREADS
}

static void conn_unlock(Connection *c)
{
	pthread_mutex_unlock(&c->lock);
}

/* Process-wide libubus lock (see top of file). */
static pthread_mutex_t libubus_lock;

static void lib_lock(void)
{
	if (pthread_mutex_trylock(&libubus_lock) == 0)
		return;
	if (PyGILState_Check()) {
		Py_BEGIN_ALLOW_THREADS
		pthread_mutex_lock(&libubus_lock);
		Py_END_ALLOW_THREADS
	} else {
		pthread_mutex_lock(&libubus_lock);
	}
}

static void lib_unlock(void)
{
	pthread_mutex_unlock(&libubus_lock);
}

static void conn_wake(Connection *c)
{
	uint64_t one = 1;
	if (c->wake_fd >= 0 && write(c->wake_fd, &one, sizeof(one)) < 0) {
		/* counter saturated or closed: a wakeup is already pending */
	}
}

static void blob_vec_push(struct blob_vec *bv, struct blob_attr *msg, const char *name)
{
	if (bv->oom)
		return;
	if (bv->n == bv->cap) {
		int cap = bv->cap ? bv->cap * 2 : 4;
		struct blob_attr **v = realloc(bv->v, cap * sizeof(*v));
		char **names = realloc(bv->names, cap * sizeof(*names));
		if (v)
			bv->v = v;
		if (names)
			bv->names = names;
		if (!v || !names) {
			bv->oom = 1;
			return;
		}
		bv->cap = cap;
	}
	bv->v[bv->n] = msg ? blob_memdup(msg) : NULL;
	bv->names[bv->n] = name ? strdup(name) : NULL;
	if ((msg && !bv->v[bv->n]) || (name && !bv->names[bv->n])) {
		free(bv->v[bv->n]);
		free(bv->names[bv->n]);
		bv->oom = 1;
		return;
	}
	bv->n++;
}

static void blob_vec_free(struct blob_vec *bv)
{
	for (int i = 0; i < bv->n; i++) {
		free(bv->v[i]);
		free(bv->names[i]);
	}
	free(bv->v);
	free(bv->names);
	memset(bv, 0, sizeof(*bv));
}

static PyObject *status_exception(int status)
{
	switch (status) {
	case UBUS_STATUS_TIMEOUT:
		return UbusTimeoutError;
	case UBUS_STATUS_NOT_FOUND:
		return UbusNotFoundError;
	case UBUS_STATUS_METHOD_NOT_FOUND:
		return UbusMethodNotFoundError;
	case UBUS_STATUS_INVALID_COMMAND:
	case UBUS_STATUS_INVALID_ARGUMENT:
		return UbusInvalidArgumentError;
	case UBUS_STATUS_PERMISSION_DENIED:
		return UbusPermissionError;
	case UBUS_STATUS_CONNECTION_FAILED:
		return UbusConnectionError;
	default:
		return UbusError;
	}
}

/* Raise the exception for a ubus status, with .code set. Returns NULL. */
static PyObject *raise_status(int status, const char *fmt, ...)
{
	char msg[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);

	PyObject *type = status_exception(status);
	PyObject *exc = PyObject_CallFunction(type, "s", msg);
	if (!exc)
		return NULL;
	PyObject *code = PyLong_FromLong(status);
	if (!code || PyObject_SetAttrString(exc, "code", code) < 0) {
		Py_XDECREF(code);
		Py_DECREF(exc);
		return NULL;
	}
	Py_DECREF(code);
	PyErr_SetObject(type, exc);
	Py_DECREF(exc);
	return NULL;
}

static PyObject *raise_not_connected(void)
{
	return raise_status(UBUS_STATUS_CONNECTION_FAILED, "Not connected to ubus");
}

/* ------------------------------------------------------------------ */
/* Python -> blobmsg                                                   */
/* ------------------------------------------------------------------ */

static int py_to_blob(struct blob_buf *b, const char *name, PyObject *o);

static int dict_to_blob(struct blob_buf *b, PyObject *dict)
{
	PyObject *key, *value;
	Py_ssize_t pos = 0;

	while (PyDict_Next(dict, &pos, &key, &value)) {
		const char *name;
		PyObject *tmp = NULL;

		if (PyUnicode_Check(key)) {
			name = PyUnicode_AsUTF8(key);
		} else if (key == Py_True || key == Py_False || key == Py_None) {
			/* same key spelling as json.dumps */
			name = key == Py_True ? "true" : key == Py_False ? "false" : "null";
		} else if (PyLong_Check(key) || PyFloat_Check(key)) {
			tmp = PyObject_Str(key);
			name = tmp ? PyUnicode_AsUTF8(tmp) : NULL;
		} else {
			PyErr_Format(PyExc_TypeError,
				     "keys must be str, int, float, bool or None, not %.100s",
				     Py_TYPE(key)->tp_name);
			return -1;
		}
		if (!name) {
			Py_XDECREF(tmp);
			return -1;
		}
		int r = py_to_blob(b, name, value);
		Py_XDECREF(tmp);
		if (r < 0)
			return -1;
	}
	return 0;
}

static int seq_to_blob(struct blob_buf *b, PyObject *seq)
{
	Py_ssize_t n = PySequence_Fast_GET_SIZE(seq);
	PyObject **items = PySequence_Fast_ITEMS(seq);

	for (Py_ssize_t i = 0; i < n; i++)
		if (py_to_blob(b, NULL, items[i]) < 0)
			return -1;
	return 0;
}

static int py_to_blob(struct blob_buf *b, const char *name, PyObject *o)
{
	int ok = 0;

	if (o == Py_None) {
		ok = !blobmsg_add_field(b, BLOBMSG_TYPE_UNSPEC, name, NULL, 0);
	} else if (PyBool_Check(o)) {
		ok = !blobmsg_add_u8(b, name, o == Py_True);
	} else if (PyLong_Check(o)) {
		int overflow;
		long long v = PyLong_AsLongLongAndOverflow(o, &overflow);
		if (overflow) {
			PyErr_SetString(PyExc_OverflowError, "int does not fit in 64 bits");
			return -1;
		}
		if (v == -1 && PyErr_Occurred())
			return -1;
		if (v >= INT32_MIN && v <= INT32_MAX)
			ok = !blobmsg_add_u32(b, name, (uint32_t)(int32_t)v);
		else
			ok = !blobmsg_add_u64(b, name, (uint64_t)v);
	} else if (PyFloat_Check(o)) {
		ok = !blobmsg_add_double(b, name, PyFloat_AS_DOUBLE(o));
	} else if (PyUnicode_Check(o)) {
		Py_ssize_t len;
		const char *s = PyUnicode_AsUTF8AndSize(o, &len);
		if (!s)
			return -1;
		ok = !blobmsg_add_field(b, BLOBMSG_TYPE_STRING, name, s, len + 1);
	} else if (PyBytes_Check(o)) {
		void *p = blobmsg_alloc_string_buffer(b, name, PyBytes_GET_SIZE(o) + 1);
		if (p) {
			memcpy(p, PyBytes_AS_STRING(o), PyBytes_GET_SIZE(o));
			((char *)p)[PyBytes_GET_SIZE(o)] = 0;
			blobmsg_add_string_buffer(b);
			ok = 1;
		}
	} else if (PyDict_Check(o) || PyList_Check(o) || PyTuple_Check(o)) {
		int is_dict = PyDict_Check(o);
		void *cookie;
		int r;

		if (Py_EnterRecursiveCall(" while converting to blobmsg"))
			return -1;
		cookie = is_dict ? blobmsg_open_table(b, name) : blobmsg_open_array(b, name);
		if (!cookie) {
			Py_LeaveRecursiveCall();
			PyErr_NoMemory();
			return -1;
		}
		if (is_dict) {
			r = dict_to_blob(b, o);
		} else {
			PyObject *seq = PySequence_Fast(o, "expected a sequence");
			r = seq ? seq_to_blob(b, seq) : -1;
			Py_XDECREF(seq);
		}
		Py_LeaveRecursiveCall();
		if (r < 0)
			return -1;
		blobmsg_close_table(b, cookie);
		return 0;
	} else {
		PyErr_Format(PyExc_TypeError, "Object of type %.100s is not serializable",
			     Py_TYPE(o)->tp_name);
		return -1;
	}

	if (!ok) {
		PyErr_NoMemory();
		return -1;
	}
	return 0;
}

/* Fill b with the top-level table from a dict (None means empty). */
static int build_message(struct blob_buf *b, PyObject *data, const char *what)
{
	blob_buf_init(b, 0);
	if (!data || data == Py_None)
		return 0;
	if (!PyDict_Check(data)) {
		PyErr_Format(PyExc_TypeError, "%s must be a dict, not %.100s", what,
			     Py_TYPE(data)->tp_name);
		return -1;
	}
	return dict_to_blob(b, data);
}

/* ------------------------------------------------------------------ */
/* blobmsg -> Python                                                   */
/* ------------------------------------------------------------------ */

static PyObject *decode_str(const char *s, size_t len)
{
	return PyUnicode_DecodeUTF8(s, len, "surrogateescape");
}

static PyObject *blob_value(struct blob_attr *attr);

static PyObject *blob_list_to_dict(struct blob_attr *data, unsigned int len)
{
	PyObject *dict = PyDict_New();
	struct blob_attr *cur;
	size_t rem;

	if (!dict)
		return NULL;
	rem = len;
	__blob_for_each_attr(cur, data, rem) {
		if (!blobmsg_check_attr(cur, true))
			continue;
		const char *name = blobmsg_name(cur);
		PyObject *key = decode_str(name, strlen(name));
		PyObject *val = key ? blob_value(cur) : NULL;
		if (!val || PyDict_SetItem(dict, key, val) < 0) {
			Py_XDECREF(key);
			Py_XDECREF(val);
			Py_DECREF(dict);
			return NULL;
		}
		Py_DECREF(key);
		Py_DECREF(val);
	}
	return dict;
}

static PyObject *blob_list_to_list(struct blob_attr *data, unsigned int len)
{
	struct blob_attr *cur;
	size_t rem;
	Py_ssize_t n = 0, i = 0;

	rem = len;
	__blob_for_each_attr(cur, data, rem)
		if (blobmsg_check_attr(cur, false))
			n++;

	PyObject *list = PyList_New(n);
	if (!list)
		return NULL;
	rem = len;
	__blob_for_each_attr(cur, data, rem) {
		if (!blobmsg_check_attr(cur, false))
			continue;
		PyObject *val = blob_value(cur);
		if (!val) {
			Py_DECREF(list);
			return NULL;
		}
		PyList_SET_ITEM(list, i++, val);
	}
	return list;
}

static PyObject *blob_value(struct blob_attr *attr)
{
	PyObject *res;

	switch (blobmsg_type(attr)) {
	case BLOBMSG_TYPE_TABLE:
	case BLOBMSG_TYPE_ARRAY:
		if (Py_EnterRecursiveCall(" while converting from blobmsg"))
			return NULL;
		if (blobmsg_type(attr) == BLOBMSG_TYPE_TABLE)
			res = blob_list_to_dict(blobmsg_data(attr), blobmsg_data_len(attr));
		else
			res = blob_list_to_list(blobmsg_data(attr), blobmsg_data_len(attr));
		Py_LeaveRecursiveCall();
		return res;
	case BLOBMSG_TYPE_STRING: {
		const char *s = blobmsg_data(attr);
		size_t max = blobmsg_data_len(attr);
		return decode_str(s, strnlen(s, max));
	}
	case BLOBMSG_TYPE_BOOL:
		return PyBool_FromLong(blobmsg_get_u8(attr));
	case BLOBMSG_TYPE_INT16:
		return PyLong_FromLong((int16_t)blobmsg_get_u16(attr));
	case BLOBMSG_TYPE_INT32:
		return PyLong_FromLong((int32_t)blobmsg_get_u32(attr));
	case BLOBMSG_TYPE_INT64:
		return PyLong_FromLongLong((int64_t)blobmsg_get_u64(attr));
	case BLOBMSG_TYPE_DOUBLE:
		return PyFloat_FromDouble(blobmsg_get_double(attr));
	default:
		Py_RETURN_NONE;
	}
}

/* Top-level ubus message (container of named blobmsg attrs) -> dict. */
static PyObject *message_to_dict(struct blob_attr *msg)
{
	if (!msg)
		return PyDict_New();
	return blob_list_to_dict(blob_data(msg), blob_len(msg));
}

/* ------------------------------------------------------------------ */
/* Work queue (filled by libubus callbacks, no GIL)                    */
/* ------------------------------------------------------------------ */

static void item_free(struct work_item *it)
{
	free(it->name);
	free(it->msg);
	free(it);
}

static void queue_push(Connection *c, struct work_item *it)
{
	list_add_tail(&it->list, &c->queue);
	conn_wake(c);
}

/* Drop queued items that point at a listener / object being removed. */
static void queue_purge(Connection *c, struct listener *l, struct server_object *so)
{
	struct work_item *it, *tmp;

	list_for_each_entry_safe(it, tmp, &c->queue, list) {
		if ((l && it->listener == l) || (so && it->sobj == so)) {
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

static void listener_cb(struct ubus_context *ctx, struct ubus_event_handler *ev,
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

static int method_cb(struct ubus_context *ctx, struct ubus_object *obj,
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

static void connection_lost_cb(struct ubus_context *ctx)
{
	/* noticed through ctx->sock.eof after each operation */
}

/* ------------------------------------------------------------------ */
/* Connection state (called with the mutex held, GIL released)         */
/* ------------------------------------------------------------------ */

static void note_eof(Connection *c)
{
	if (c->ctx && c->ctx->sock.eof)
		c->lost = 1;
}

static int conn_reconnect(Connection *c)
{
	struct listener *l;
	int ret;

	lib_lock();
	ret = ubus_reconnect(c->ctx, c->socket_path);
	if (ret != UBUS_STATUS_OK) {
		lib_unlock();
		return UBUS_STATUS_CONNECTION_FAILED;
	}
	/* ubus_reconnect re-adds objects; event patterns must be sent again */
	list_for_each_entry(l, &c->listeners, list)
		ubus_register_event_handler(c->ctx, &l->ev, l->pattern);
	lib_unlock();
	c->lost = 0;
	c->gen++;
	return UBUS_STATUS_OK;
}

/* Make sure the socket is usable before sending a request, so a request is
 * never written to a socket ubusd already closed. */
static int conn_ensure(Connection *c)
{
	if (!c->ctx)
		return UBUS_STATUS_CONNECTION_FAILED;
	if (!c->lost) {
		struct pollfd p = { .fd = c->ctx->sock.fd, .events = POLLRDHUP };
		if (poll(&p, 1, 0) > 0 && (p.revents & (POLLHUP | POLLERR | POLLRDHUP | POLLNVAL)))
			c->lost = 1;
	}
	if (!c->lost)
		return UBUS_STATUS_OK;
	if (!c->auto_reconnect)
		return UBUS_STATUS_CONNECTION_FAILED;
	return conn_reconnect(c);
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

/* ------------------------------------------------------------------ */
/* Connection lifecycle                                                */
/* ------------------------------------------------------------------ */

static void listener_free(struct listener *l)
{
	free(l->pattern);
	free(l);
}

static void sobj_free(struct server_object *so)
{
	for (int i = 0; i < so->obj.n_methods; i++) {
		struct ubus_method *m = &so->methods[i];
		for (int j = 0; j < m->n_policy; j++)
			free((char *)m->policy[j].name);
		free((void *)m->policy);
		free((char *)m->name);
	}
	free(so->methods);
	free(so->name);
	free(so);
}

/* Tear down the libubus side; Python references are returned in *drop so
 * the caller can release them after unlocking. */
static void conn_close_locked(Connection *c, PyObject *drop)
{
	struct listener *l, *ltmp;
	struct server_object *so, *stmp;
	struct work_item *it, *itmp;

	list_for_each_entry_safe(it, itmp, &c->queue, list) {
		list_del(&it->list);
		item_free(it);
	}
	if (c->ctx) {
		lib_lock();
		ubus_free(c->ctx);
		lib_unlock();
		c->ctx = NULL;
	}
	list_for_each_entry_safe(l, ltmp, &c->listeners, list) {
		list_del(&l->list);
		if (drop && l->callback)
			PyList_Append(drop, l->callback);
		Py_XDECREF(l->callback);
		listener_free(l);
	}
	list_for_each_entry_safe(so, stmp, &c->sobjs, list) {
		list_del(&so->list);
		if (drop && so->callbacks)
			PyList_Append(drop, so->callbacks);
		Py_XDECREF(so->callbacks);
		sobj_free(so);
	}
	c->lost = 0;
	c->gen++;
}

static void conn_close(Connection *c)
{
	PyObject *drop = PyList_New(0);

	conn_lock(c);
	conn_close_locked(c, drop);
	conn_unlock(c);
	if (c->id_cache)
		PyDict_Clear(c->id_cache);
	if (drop) {
		Py_DECREF(drop);
	} else {
		PyErr_Clear();
	}
}

/* ubus_connect() runs uloop_init(), which takes over SIGINT/SIGTERM/SIGCHLD
 * (SIGTERM would then only set a flag). Keep the process' own handlers. */
static const int uloop_signals[] = { SIGINT, SIGTERM, SIGCHLD, SIGPIPE };

static struct ubus_context *connect_keep_signals(const char *path)
{
	struct sigaction old[sizeof(uloop_signals) / sizeof(uloop_signals[0])];
	struct ubus_context *ctx;
	size_t i, n = sizeof(uloop_signals) / sizeof(uloop_signals[0]);

	lib_lock();
	for (i = 0; i < n; i++)
		sigaction(uloop_signals[i], NULL, &old[i]);
	ctx = ubus_connect(path);
	for (i = 0; i < n; i++)
		sigaction(uloop_signals[i], &old[i], NULL);
	lib_unlock();
	return ctx;
}

static int conn_open(Connection *c)
{
	struct ubus_context *ctx;

	Py_BEGIN_ALLOW_THREADS
	ctx = connect_keep_signals(c->socket_path);
	Py_END_ALLOW_THREADS
	if (!ctx) {
		raise_status(UBUS_STATUS_CONNECTION_FAILED, "Failed to connect to ubus socket '%s'",
			     c->socket_path ? c->socket_path : UBUS_UNIX_SOCKET);
		return -1;
	}
	ctx->connection_lost = connection_lost_cb;
	conn_lock(c);
	c->ctx = ctx;
	c->lost = 0;
	c->gen++;
	conn_unlock(c);
	return 0;
}

static PyObject *Connection_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
	Connection *c = (Connection *)type->tp_alloc(type, 0);
	pthread_mutexattr_t attr;

	if (!c)
		return NULL;
	c->wake_fd = -1;
	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&c->lock, &attr);
	pthread_mutexattr_destroy(&attr);
	INIT_LIST_HEAD(&c->queue);
	INIT_LIST_HEAD(&c->listeners);
	INIT_LIST_HEAD(&c->sobjs);
	c->timeout_ms = DEFAULT_TIMEOUT_MS;
	c->auto_reconnect = 1;
	c->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (c->wake_fd < 0) {
		PyErr_SetFromErrno(PyExc_OSError);
		Py_DECREF(c);
		return NULL;
	}
	c->id_cache = PyDict_New();
	if (!c->id_cache) {
		Py_DECREF(c);
		return NULL;
	}
	return (PyObject *)c;
}

static int Connection_init(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "socket_path", "timeout", "auto_reconnect", "connect", NULL };
	const char *path = NULL;
	int timeout = DEFAULT_TIMEOUT_MS, auto_reconnect = 1, do_connect = 1;

	if (!PyArg_ParseTupleAndKeywords(args, kwds, "|zipp", kwlist, &path, &timeout,
					 &auto_reconnect, &do_connect))
		return -1;
	if (timeout < 0) {
		PyErr_SetString(PyExc_ValueError, "timeout must be >= 0 (0 waits forever)");
		return -1;
	}
	if (c->ctx)
		conn_close(c);
	free(c->socket_path);
	c->socket_path = path ? strdup(path) : NULL;
	if (path && !c->socket_path) {
		PyErr_NoMemory();
		return -1;
	}
	c->timeout_ms = timeout;
	c->auto_reconnect = auto_reconnect;
	if (do_connect && conn_open(c) < 0)
		return -1;
	return 0;
}

static int Connection_traverse(Connection *c, visitproc visit, void *arg)
{
	struct listener *l;
	struct server_object *so;

	Py_VISIT(c->id_cache);
	/* lists may be changing in a thread without the GIL; skipping them only
	 * keeps the objects alive longer */
	if (pthread_mutex_trylock(&c->lock) != 0)
		return 0;
	list_for_each_entry(l, &c->listeners, list) {
		int r = l->callback ? visit(l->callback, arg) : 0;
		if (r) {
			pthread_mutex_unlock(&c->lock);
			return r;
		}
	}
	list_for_each_entry(so, &c->sobjs, list) {
		int r = so->callbacks ? visit(so->callbacks, arg) : 0;
		if (r) {
			pthread_mutex_unlock(&c->lock);
			return r;
		}
	}
	pthread_mutex_unlock(&c->lock);
	return 0;
}

static int Connection_clear(Connection *c)
{
	conn_lock(c);
	conn_close_locked(c, NULL);
	conn_unlock(c);
	Py_CLEAR(c->id_cache);
	return 0;
}

static void Connection_dealloc(Connection *c)
{
	PyObject_GC_UnTrack(c);
	if (c->weakreflist)
		PyObject_ClearWeakRefs((PyObject *)c);
	Connection_clear(c);
	if (c->wake_fd >= 0)
		close(c->wake_fd);
	free(c->socket_path);
	pthread_mutex_destroy(&c->lock);
	Py_TYPE(c)->tp_free((PyObject *)c);
}

/* ------------------------------------------------------------------ */
/* Connection methods                                                  */
/* ------------------------------------------------------------------ */

static PyObject *Connection_connect(Connection *c, PyObject *noargs)
{
	if (c->ctx)
		return raise_status(UBUS_STATUS_UNKNOWN_ERROR, "Already connected");
	if (conn_open(c) < 0)
		return NULL;
	Py_RETURN_NONE;
}

static PyObject *Connection_close(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "deregister", NULL };
	int deregister = 1;

	if (!PyArg_ParseTupleAndKeywords(args, kwds, "|p", kwlist, &deregister))
		return NULL;
	/* closing the socket deregisters everything on the ubusd side */
	conn_close(c);
	Py_RETURN_NONE;
}

static PyObject *Connection_reconnect(Connection *c, PyObject *noargs)
{
	int st;

	if (!c->ctx)
		return raise_not_connected();
	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	st = c->ctx ? conn_reconnect(c) : UBUS_STATUS_CONNECTION_FAILED;
	pthread_mutex_unlock(&c->lock);
	Py_END_ALLOW_THREADS
	if (st)
		return raise_status(st, "Reconnect to ubus failed");
	Py_RETURN_NONE;
}

/* Parse a call timeout the way python3-ubus does: int >= 0, ms. */
static int parse_timeout(PyObject *o, int def, int *out)
{
	if (!o || o == Py_None) {
		*out = def;
		return 0;
	}
	if (!PyLong_Check(o) || PyBool_Check(o)) {
		PyErr_SetString(PyExc_TypeError, "timeout must be an int (milliseconds)");
		return -1;
	}
	long v = PyLong_AsLong(o);
	if (v == -1 && PyErr_Occurred())
		return -1;
	if (v > INT_MAX) {
		PyErr_SetString(PyExc_OverflowError, "timeout is too large");
		return -1;
	}
	if (v < 0) {
		PyErr_SetString(PyExc_TypeError, "timeout can't be lower than 0");
		return -1;
	}
	*out = (int)v;
	return 0;
}

static void call_data_cb(struct ubus_request *req, int type, struct blob_attr *msg)
{
	if (msg)
		blob_vec_push(req->priv, msg, NULL);
}

static int lookup_id_locked(Connection *c, const char *obj, uint32_t *id)
{
	int st;

	lib_lock();
	st = ubus_lookup_id(c->ctx, obj, id);
	lib_unlock();
	return st;
}

/* ubus_invoke() without holding the libubus lock while waiting: the reply may
 * come from another connection of this process. Connection mutex held. */
static int invoke(Connection *c, uint32_t id, const char *method, struct blob_attr *msg,
		  struct blob_vec *bv, int timeout)
{
	struct ubus_request req;
	int64_t end = timeout ? now_ms() + timeout : 0;
	int st;

	lib_lock();
	st = ubus_invoke_async(c->ctx, id, method, msg, &req);
	if (st == UBUS_STATUS_OK) {
		req.data_cb = call_data_cb;
		req.priv = bv;
		ubus_complete_request_async(c->ctx, &req);
	}
	lib_unlock();
	if (st != UBUS_STATUS_OK)
		return st;

	while (!req.status_msg) {
		struct pollfd p = { .fd = c->ctx->sock.fd, .events = POLLIN };
		int wait = -1;

		if (c->ctx->sock.eof) {
			st = UBUS_STATUS_CONNECTION_FAILED;
			break;
		}
		if (timeout) {
			int64_t rem = end - now_ms();
			if (rem <= 0) {
				st = UBUS_STATUS_TIMEOUT;
				break;
			}
			wait = rem > INT_MAX ? INT_MAX : (int)rem;
		}
		if (poll(&p, 1, wait) > 0) {
			lib_lock();
			ubus_handle_event(c->ctx);
			lib_unlock();
		}
	}
	if (req.status_msg)
		return req.status_code;
	lib_lock();
	ubus_abort_request(c->ctx, &req);
	lib_unlock();
	return st;
}

static PyObject *replies_to_list(struct blob_vec *bv)
{
	PyObject *list = PyList_New(bv->n);
	if (!list)
		return NULL;
	for (int i = 0; i < bv->n; i++) {
		PyObject *d = message_to_dict(bv->v[i]);
		if (!d) {
			Py_DECREF(list);
			return NULL;
		}
		PyList_SET_ITEM(list, i, d);
	}
	return list;
}

/* Shared by call() and call_one(): returns the reply vector or NULL. */
static int do_call(Connection *c, PyObject *args, PyObject *kwds, struct blob_vec *bv)
{
	static char *kwlist[] = { "object", "method", "arguments", "timeout", NULL };
	PyObject *obj_name, *method_name, *arguments = NULL, *timeout_obj = NULL;
	const char *obj, *method;
	uint32_t id = 0;
	int timeout, st, looked = 0, lookup_failed = 0;
	unsigned int gen;

	if (!c->ctx) {
		raise_not_connected();
		return -1;
	}
	if (!PyArg_ParseTupleAndKeywords(args, kwds, "UU|OO", kwlist, &obj_name, &method_name,
					 &arguments, &timeout_obj))
		return -1;
	if (parse_timeout(timeout_obj, c->timeout_ms, &timeout) < 0)
		return -1;
	if (!(obj = PyUnicode_AsUTF8(obj_name)) || !(method = PyUnicode_AsUTF8(method_name)))
		return -1;
	if (build_message(&tls_buf, arguments, "arguments") < 0)
		return -1;

	if (c->cache_gen != c->gen) {
		PyDict_Clear(c->id_cache);
		c->cache_gen = c->gen;
	}
	PyObject *cached = PyDict_GetItemWithError(c->id_cache, obj_name);
	if (cached)
		id = (uint32_t)PyLong_AsUnsignedLong(cached);
	else if (PyErr_Occurred())
		return -1;
	gen = c->cache_gen;

	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	st = conn_ensure(c);
	if (st == UBUS_STATUS_OK) {
		if (c->gen != gen)
			id = 0;
		if (!id) {
			st = lookup_id_locked(c, obj, &id);
			looked = 1;
			lookup_failed = st != UBUS_STATUS_OK;
		}
		if (st == UBUS_STATUS_OK) {
			st = invoke(c, id, method, tls_buf.head, bv, timeout);
			if (st == UBUS_STATUS_NOT_FOUND && !looked) {
				/* cached id may belong to an object that was re-registered */
				uint32_t fresh;
				int lst = lookup_id_locked(c, obj, &fresh);
				looked = 1;
				if (lst != UBUS_STATUS_OK) {
					lookup_failed = 1;
				} else if (fresh != id) {
					id = fresh;
					blob_vec_free(bv);
					st = invoke(c, id, method, tls_buf.head, bv, timeout);
				}
			}
		}
		note_eof(c);
	}
	gen = c->gen;
	pthread_mutex_unlock(&c->lock);
	Py_END_ALLOW_THREADS

	if (looked && gen == c->cache_gen) {
		if (lookup_failed) {
			if (PyDict_DelItem(c->id_cache, obj_name) < 0)
				PyErr_Clear();
		} else {
			PyObject *v = PyLong_FromUnsignedLong(id);
			if (!v || PyDict_SetItem(c->id_cache, obj_name, v) < 0)
				PyErr_Clear();
			Py_XDECREF(v);
		}
	}

	if (st != UBUS_STATUS_OK) {
		blob_vec_free(bv);
		if (lookup_failed && st == UBUS_STATUS_NOT_FOUND)
			raise_status(st, "Object '%s' was not found", obj);
		else
			raise_status(st, "ubus call %s %s failed: %s", obj, method, ubus_strerror(st));
		return -1;
	}
	if (bv->oom) {
		blob_vec_free(bv);
		PyErr_NoMemory();
		return -1;
	}
	return 0;
}

static PyObject *Connection_call(Connection *c, PyObject *args, PyObject *kwds)
{
	struct blob_vec bv = { 0 };
	PyObject *res;

	if (do_call(c, args, kwds, &bv) < 0)
		return NULL;
	res = replies_to_list(&bv);
	blob_vec_free(&bv);
	return res;
}

static PyObject *Connection_call_one(Connection *c, PyObject *args, PyObject *kwds)
{
	struct blob_vec bv = { 0 };
	PyObject *res;

	if (do_call(c, args, kwds, &bv) < 0)
		return NULL;
	if (bv.n)
		res = message_to_dict(bv.v[0]);
	else
		res = Py_NewRef(Py_None);
	blob_vec_free(&bv);
	return res;
}

static void lookup_cb(struct ubus_context *ctx, struct ubus_object_data *obj, void *priv)
{
	if (obj->path)
		blob_vec_push(priv, obj->signature, obj->path);
}

static PyObject *Connection_objects(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "path", NULL };
	const char *path = "*";
	struct blob_vec bv = { 0 };
	int st;

	if (!c->ctx)
		return raise_not_connected();
	if (!PyArg_ParseTupleAndKeywords(args, kwds, "|s", kwlist, &path))
		return NULL;

	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	st = conn_ensure(c);
	if (st == UBUS_STATUS_OK) {
		lib_lock();
		st = ubus_lookup(c->ctx, path, lookup_cb, &bv);
		lib_unlock();
		note_eof(c);
	}
	pthread_mutex_unlock(&c->lock);
	Py_END_ALLOW_THREADS

	if (st != UBUS_STATUS_OK && st != UBUS_STATUS_NOT_FOUND) {
		blob_vec_free(&bv);
		return raise_status(st, "ubus list failed: %s", ubus_strerror(st));
	}
	if (bv.oom) {
		blob_vec_free(&bv);
		return PyErr_NoMemory();
	}

	PyObject *res = PyDict_New();
	for (int i = 0; res && i < bv.n; i++) {
		PyObject *key = decode_str(bv.names[i], strlen(bv.names[i]));
		PyObject *sig = bv.v[i] ? blob_list_to_dict(blob_data(bv.v[i]), blob_len(bv.v[i]))
					: PyDict_New();
		if (!key || !sig || PyDict_SetItem(res, key, sig) < 0)
			Py_CLEAR(res);
		Py_XDECREF(key);
		Py_XDECREF(sig);
	}
	blob_vec_free(&bv);
	return res;
}

static PyObject *Connection_send(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "event", "data", NULL };
	const char *event;
	PyObject *data;
	int st;

	if (!c->ctx)
		return raise_not_connected();
	if (!PyArg_ParseTupleAndKeywords(args, kwds, "sO!", kwlist, &event, &PyDict_Type, &data))
		return NULL;
	if (build_message(&tls_buf, data, "data") < 0)
		return NULL;

	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	st = conn_ensure(c);
	if (st == UBUS_STATUS_OK) {
		lib_lock();
		st = ubus_send_event(c->ctx, event, tls_buf.head);
		lib_unlock();
		note_eof(c);
	}
	pthread_mutex_unlock(&c->lock);
	Py_END_ALLOW_THREADS

	if (st != UBUS_STATUS_OK)
		return raise_status(st, "ubus send %s failed: %s", event, ubus_strerror(st));
	Py_RETURN_TRUE;
}

static int add_listener(Connection *c, PyObject *pattern_obj, PyObject *callback)
{
	const char *pattern;
	struct listener *l;
	int st;

	if (!PyUnicode_Check(pattern_obj)) {
		PyErr_SetString(PyExc_TypeError, "event must be a str");
		return -1;
	}
	if (!PyCallable_Check(callback)) {
		PyErr_SetString(PyExc_TypeError, "callback must be callable");
		return -1;
	}
	if (!(pattern = PyUnicode_AsUTF8(pattern_obj)))
		return -1;
	l = calloc(1, sizeof(*l));
	if (!l || !(l->pattern = strdup(pattern))) {
		free(l);
		PyErr_NoMemory();
		return -1;
	}
	l->conn = c;
	l->ev.cb = listener_cb;
	Py_INCREF(callback);
	l->callback = callback;

	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	st = conn_ensure(c);
	if (st == UBUS_STATUS_OK) {
		lib_lock();
		st = ubus_register_event_handler(c->ctx, &l->ev, l->pattern);
		lib_unlock();
		note_eof(c);
	}
	if (st == UBUS_STATUS_OK)
		list_add_tail(&l->list, &c->listeners);
	pthread_mutex_unlock(&c->lock);
	Py_END_ALLOW_THREADS

	if (st != UBUS_STATUS_OK) {
		Py_DECREF(callback);
		listener_free(l);
		raise_status(st, "ubus listen %s failed: %s", pattern, ubus_strerror(st));
		return -1;
	}
	return 0;
}

static PyObject *Connection_listen(Connection *c, PyObject *args)
{
	Py_ssize_t n = PyTuple_GET_SIZE(args);

	if (!c->ctx)
		return raise_not_connected();
	if (n == 0) {
		PyErr_SetString(PyExc_TypeError, "listen() needs (event, callback) pairs");
		return NULL;
	}
	/* listen(event, callback) */
	if (n == 2 && PyUnicode_Check(PyTuple_GET_ITEM(args, 0))) {
		if (add_listener(c, PyTuple_GET_ITEM(args, 0), PyTuple_GET_ITEM(args, 1)) < 0)
			return NULL;
		Py_RETURN_NONE;
	}
	/* listen((event, callback), ...) like python3-ubus; validate all first */
	for (Py_ssize_t i = 0; i < n; i++) {
		PyObject *pair = PyTuple_GET_ITEM(args, i);
		if (!PyTuple_Check(pair) || PyTuple_GET_SIZE(pair) != 2 ||
		    !PyUnicode_Check(PyTuple_GET_ITEM(pair, 0)) ||
		    !PyCallable_Check(PyTuple_GET_ITEM(pair, 1))) {
			PyErr_SetString(PyExc_TypeError,
					"each argument must be an (event: str, callback) tuple");
			return NULL;
		}
	}
	for (Py_ssize_t i = 0; i < n; i++) {
		PyObject *pair = PyTuple_GET_ITEM(args, i);
		if (add_listener(c, PyTuple_GET_ITEM(pair, 0), PyTuple_GET_ITEM(pair, 1)) < 0)
			return NULL;
	}
	Py_RETURN_NONE;
}

static PyObject *Connection_unlisten(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "event", "callback", NULL };
	const char *pattern;
	PyObject *callback = NULL, *drop;
	struct listener *l, *tmp;
	long removed = 0;

	if (!PyArg_ParseTupleAndKeywords(args, kwds, "s|O", kwlist, &pattern, &callback))
		return NULL;
	if (callback == Py_None)
		callback = NULL;
	if (!(drop = PyList_New(0)))
		return NULL;

	conn_lock(c);
	list_for_each_entry_safe(l, tmp, &c->listeners, list) {
		if (strcmp(l->pattern, pattern) || (callback && l->callback != callback))
			continue;
		if (c->ctx) {
			lib_lock();
			ubus_unregister_event_handler(c->ctx, &l->ev);
			lib_unlock();
		}
		queue_purge(c, l, NULL);
		list_del(&l->list);
		if (PyList_Append(drop, l->callback) < 0)
			PyErr_Clear();
		Py_DECREF(l->callback);
		listener_free(l);
		removed++;
	}
	if (c->ctx)
		note_eof(c);
	conn_unlock(c);
	Py_DECREF(drop);
	return PyLong_FromLong(removed);
}

/* Validate add() arguments with python3-ubus' rules (TypeError otherwise). */
static int check_methods(PyObject *methods)
{
	PyObject *name, *spec;
	Py_ssize_t pos = 0;

	if (!PyDict_Check(methods))
		goto bad;
	while (PyDict_Next(methods, &pos, &name, &spec)) {
		if (!PyUnicode_Check(name) || !PyDict_Check(spec) || PyDict_GET_SIZE(spec) != 2)
			goto bad;
		PyObject *sig = PyDict_GetItemString(spec, "signature");
		PyObject *fn = PyDict_GetItemString(spec, "method");
		if (!sig || !PyDict_Check(sig) || !fn || !PyCallable_Check(fn))
			goto bad;
		PyObject *arg, *type;
		Py_ssize_t spos = 0;
		while (PyDict_Next(sig, &spos, &arg, &type)) {
			if (!PyUnicode_Check(arg) || !PyLong_Check(type))
				goto bad;
			long t = PyLong_AsLong(type);
			if (t < 0 || t > BLOBMSG_TYPE_LAST) {
				PyErr_Clear();
				goto bad;
			}
		}
	}
	return 0;
bad:
	PyErr_SetString(PyExc_TypeError,
			"methods must be {name: {'signature': {arg: BLOBMSG_TYPE_*}, 'method': callable}}");
	return -1;
}

static struct server_object *sobj_build(Connection *c, const char *name, PyObject *methods,
					int strict)
{
	Py_ssize_t n = PyDict_GET_SIZE(methods), pos = 0, i = 0;
	struct server_object *so = calloc(1, sizeof(*so));
	PyObject *mname, *spec;

	if (!so)
		goto oom;
	so->conn = c;
	so->strict = strict;
	so->name = strdup(name);
	so->methods = calloc(n ? n : 1, sizeof(*so->methods));
	so->callbacks = PyTuple_New(n);
	if (!so->name || !so->methods || !so->callbacks)
		goto oom;

	while (PyDict_Next(methods, &pos, &mname, &spec)) {
		struct ubus_method *m = &so->methods[i];
		PyObject *sig = PyDict_GetItemString(spec, "signature");
		PyObject *fn = PyDict_GetItemString(spec, "method");
		Py_ssize_t np = PyDict_GET_SIZE(sig), spos = 0, j = 0;
		struct blobmsg_policy *pol = calloc(np ? np : 1, sizeof(*pol));
		PyObject *arg, *type;

		so->obj.n_methods = (int)(i + 1);
		m->name = strdup(PyUnicode_AsUTF8(mname));
		m->handler = method_cb;
		m->policy = pol;
		if (!m->name || !pol)
			goto oom;
		while (PyDict_Next(sig, &spos, &arg, &type)) {
			pol[j].name = strdup(PyUnicode_AsUTF8(arg));
			pol[j].type = (enum blobmsg_type)PyLong_AsLong(type);
			m->n_policy = (int)(++j);
			if (!pol[j - 1].name)
				goto oom;
		}
		Py_INCREF(fn);
		PyTuple_SET_ITEM(so->callbacks, i, fn);
		i++;
	}
	so->obj.n_methods = (int)n;
	so->type.name = so->name;
	so->type.methods = so->methods;
	so->type.n_methods = (int)n;
	so->obj.name = so->name;
	so->obj.type = &so->type;
	so->obj.methods = so->methods;
	return so;
oom:
	PyErr_NoMemory();
	if (so) {
		Py_XDECREF(so->callbacks);
		sobj_free(so);
	}
	return NULL;
}

static PyObject *Connection_add(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "object_name", "methods", "strict", NULL };
	const char *name;
	PyObject *methods;
	int strict = 1, st;
	struct server_object *so;

	if (!c->ctx)
		return raise_not_connected();
	if (!PyArg_ParseTupleAndKeywords(args, kwds, "sO|$p", kwlist, &name, &methods, &strict))
		return NULL;
	if (check_methods(methods) < 0)
		return NULL;
	if (!(so = sobj_build(c, name, methods, strict)))
		return NULL;

	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	st = conn_ensure(c);
	if (st == UBUS_STATUS_OK) {
		lib_lock();
		st = ubus_add_object(c->ctx, &so->obj);
		lib_unlock();
		note_eof(c);
	}
	if (st == UBUS_STATUS_OK)
		list_add_tail(&so->list, &c->sobjs);
	pthread_mutex_unlock(&c->lock);
	Py_END_ALLOW_THREADS

	if (st != UBUS_STATUS_OK) {
		Py_DECREF(so->callbacks);
		sobj_free(so);
		return raise_status(st, "ubus add %s failed: %s", name, ubus_strerror(st));
	}
	Py_RETURN_NONE;
}

static PyObject *Connection_remove(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "object_name", NULL };
	const char *name;
	struct server_object *so, *tmp, *found = NULL;

	if (!PyArg_ParseTupleAndKeywords(args, kwds, "s", kwlist, &name))
		return NULL;
	conn_lock(c);
	list_for_each_entry_safe(so, tmp, &c->sobjs, list) {
		if (!strcmp(so->name, name)) {
			found = so;
			break;
		}
	}
	if (found) {
		queue_purge(c, NULL, found);
		if (c->ctx) {
			lib_lock();
			ubus_remove_object(c->ctx, &found->obj);
			lib_unlock();
			note_eof(c);
		}
		list_del(&found->list);
	}
	conn_unlock(c);
	if (!found)
		return raise_status(UBUS_STATUS_NOT_FOUND, "Object '%s' was not added", name);
	Py_DECREF(found->callbacks);
	sobj_free(found);
	Py_RETURN_NONE;
}

static PyObject *Connection_loop(Connection *c, PyObject *args, PyObject *kwds)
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

static PyObject *Connection_interrupt(Connection *c, PyObject *noargs)
{
	c->stop = 1;
	conn_wake(c);
	Py_RETURN_NONE;
}

static PyObject *Connection_enter(Connection *c, PyObject *noargs)
{
	return Py_NewRef(c);
}

static PyObject *Connection_exit(Connection *c, PyObject *args)
{
	conn_close(c);
	Py_RETURN_FALSE;
}

static PyObject *Connection_get_connected(Connection *c, void *closure)
{
	return PyBool_FromLong(c->ctx != NULL);
}

static PyObject *Connection_get_socket_path(Connection *c, void *closure)
{
	if (!c->ctx)
		Py_RETURN_NONE;
	return PyUnicode_FromString(c->socket_path ? c->socket_path : UBUS_UNIX_SOCKET);
}

static PyObject *Connection_get_timeout(Connection *c, void *closure)
{
	return PyLong_FromLong(c->timeout_ms);
}

static int Connection_set_timeout(Connection *c, PyObject *v, void *closure)
{
	int t;
	if (!v) {
		PyErr_SetString(PyExc_AttributeError, "can't delete timeout");
		return -1;
	}
	if (parse_timeout(v, c->timeout_ms, &t) < 0)
		return -1;
	c->timeout_ms = t;
	return 0;
}

static PyObject *Connection_get_auto_reconnect(Connection *c, void *closure)
{
	return PyBool_FromLong(c->auto_reconnect);
}

static int Connection_set_auto_reconnect(Connection *c, PyObject *v, void *closure)
{
	int b = v ? PyObject_IsTrue(v) : -1;
	if (b < 0) {
		if (!v)
			PyErr_SetString(PyExc_AttributeError, "can't delete auto_reconnect");
		return -1;
	}
	c->auto_reconnect = b;
	return 0;
}

static PyMethodDef Connection_methods[] = {
	{ "connect", (PyCFunction)Connection_connect, METH_NOARGS,
	  "connect()\n\nOpen the connection (only needed after close() or connect=False)." },
	{ "close", (PyCFunction)(void (*)(void))Connection_close, METH_VARARGS | METH_KEYWORDS,
	  "close(deregister=True)\n\nClose the connection; removes its objects and listeners." },
	{ "disconnect", (PyCFunction)(void (*)(void))Connection_close, METH_VARARGS | METH_KEYWORDS,
	  "Alias of close()." },
	{ "reconnect", (PyCFunction)Connection_reconnect, METH_NOARGS,
	  "reconnect()\n\nReconnect now, restoring objects and listeners." },
	{ "call", (PyCFunction)(void (*)(void))Connection_call, METH_VARARGS | METH_KEYWORDS,
	  "call(object, method, arguments=None, timeout=None) -> list\n\n"
	  "Invoke a method; returns every reply as a list of dicts. timeout is in ms\n"
	  "(None = connection default, 0 = wait forever)." },
	{ "call_one", (PyCFunction)(void (*)(void))Connection_call_one, METH_VARARGS | METH_KEYWORDS,
	  "call_one(object, method, arguments=None, timeout=None) -> dict | None\n\n"
	  "Like call(), returning only the first reply (None if there was none)." },
	{ "objects", (PyCFunction)(void (*)(void))Connection_objects, METH_VARARGS | METH_KEYWORDS,
	  "objects(path='*') -> dict\n\n{path: {method: {argument: BLOBMSG_TYPE_*}}}" },
	{ "send", (PyCFunction)(void (*)(void))Connection_send, METH_VARARGS | METH_KEYWORDS,
	  "send(event, data) -> True\n\nBroadcast an event." },
	{ "listen", (PyCFunction)Connection_listen, METH_VARARGS,
	  "listen(event, callback) or listen((event, callback), ...)\n\n"
	  "Register callback(event, data); callbacks run inside loop()." },
	{ "unlisten", (PyCFunction)(void (*)(void))Connection_unlisten, METH_VARARGS | METH_KEYWORDS,
	  "unlisten(event, callback=None) -> int\n\nRemove listeners; returns how many." },
	{ "add", (PyCFunction)(void (*)(void))Connection_add, METH_VARARGS | METH_KEYWORDS,
	  "add(object_name, methods, *, strict=True)\n\n"
	  "Publish an object. methods = {name: {'signature': {arg: BLOBMSG_TYPE_*},\n"
	  "'method': fn(handler, data)}}. With strict, calls must match the signature\n"
	  "exactly. fn may return an int ubus status. Handlers run inside loop()." },
	{ "remove", (PyCFunction)(void (*)(void))Connection_remove, METH_VARARGS | METH_KEYWORDS,
	  "remove(object_name)\n\nWithdraw an object published with add()." },
	{ "loop", (PyCFunction)(void (*)(void))Connection_loop, METH_VARARGS | METH_KEYWORDS,
	  "loop(timeout=-1)\n\nProcess events and method calls for timeout ms\n"
	  "(-1 = until interrupt(), 0 = only what is already waiting)." },
	{ "interrupt", (PyCFunction)Connection_interrupt, METH_NOARGS,
	  "interrupt()\n\nMake a running (or the next) loop() return. Thread-safe." },
	{ "__enter__", (PyCFunction)Connection_enter, METH_NOARGS, NULL },
	{ "__exit__", (PyCFunction)Connection_exit, METH_VARARGS, NULL },
	{ NULL }
};

static PyGetSetDef Connection_getset[] = {
	{ "connected", (getter)Connection_get_connected, NULL, "True while connected.", NULL },
	{ "socket_path", (getter)Connection_get_socket_path, NULL,
	  "Socket path while connected, else None.", NULL },
	{ "timeout", (getter)Connection_get_timeout, (setter)Connection_set_timeout,
	  "Default call timeout in ms (0 = forever).", NULL },
	{ "auto_reconnect", (getter)Connection_get_auto_reconnect,
	  (setter)Connection_set_auto_reconnect, "Reconnect automatically if ubusd restarts.", NULL },
	{ NULL }
};

static PyTypeObject ConnectionType = {
	PyVarObject_HEAD_INIT(NULL, 0)
	.tp_name = "pyubus._ubus.Connection",
	.tp_doc = "Connection(socket_path=None, timeout=30000, auto_reconnect=True, connect=True)\n\n"
		  "One ubus connection. Safe to share between threads; calls release the GIL.",
	.tp_basicsize = sizeof(Connection),
	.tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_BASETYPE | Py_TPFLAGS_HAVE_GC,
	.tp_new = Connection_new,
	.tp_init = (initproc)Connection_init,
	.tp_dealloc = (destructor)Connection_dealloc,
	.tp_traverse = (traverseproc)Connection_traverse,
	.tp_clear = (inquiry)Connection_clear,
	.tp_weaklistoffset = offsetof(Connection, weakreflist),
	.tp_methods = Connection_methods,
	.tp_getset = Connection_getset,
};

/* ------------------------------------------------------------------ */
/* ResponseHandler                                                     */
/* ------------------------------------------------------------------ */

static PyObject *ResponseHandler_new(PyTypeObject *type, PyObject *args, PyObject *kwds)
{
	ResponseHandler *h = (ResponseHandler *)type->tp_alloc(type, 0);
	return (PyObject *)h;
}

static PyObject *ResponseHandler_reply(ResponseHandler *h, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "data", NULL };
	struct blob_buf b = { 0 };
	PyObject *data;
	Connection *c = h->conn;
	int st;

	if (!h->item || !c)
		return raise_status(UBUS_STATUS_UNKNOWN_ERROR,
				    "reply() can only be used inside a method handler");
	if (!PyArg_ParseTupleAndKeywords(args, kwds, "O!", kwlist, &PyDict_Type, &data))
		return NULL;
	if (build_message(&b, data, "data") < 0) {
		blob_buf_free(&b);
		return NULL;
	}

	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	if (c->ctx && h->item->gen == c->gen) {
		lib_lock();
		st = ubus_send_reply(c->ctx, &h->item->dreq, b.head);
		lib_unlock();
		note_eof(c);
	} else {
		st = UBUS_STATUS_CONNECTION_FAILED;
	}
	pthread_mutex_unlock(&c->lock);
	Py_END_ALLOW_THREADS

	blob_buf_free(&b);
	if (st != UBUS_STATUS_OK)
		return raise_status(st, "reply failed: %s", ubus_strerror(st));
	Py_RETURN_NONE;
}

static int ResponseHandler_traverse(ResponseHandler *h, visitproc visit, void *arg)
{
	Py_VISIT(h->conn);
	return 0;
}

static int ResponseHandler_clear(ResponseHandler *h)
{
	h->item = NULL;
	Py_CLEAR(h->conn);
	return 0;
}

static void ResponseHandler_dealloc(ResponseHandler *h)
{
	PyObject_GC_UnTrack(h);
	ResponseHandler_clear(h);
	Py_TYPE(h)->tp_free((PyObject *)h);
}

static PyMethodDef ResponseHandler_methods[] = {
	{ "reply", (PyCFunction)(void (*)(void))ResponseHandler_reply, METH_VARARGS | METH_KEYWORDS,
	  "reply(data)\n\nSend a reply (dict) to the caller; may be called several times." },
	{ NULL }
};

static PyTypeObject ResponseHandlerType = {
	PyVarObject_HEAD_INIT(NULL, 0)
	.tp_name = "pyubus._ubus.ResponseHandler",
	.tp_doc = "Passed to method handlers; use reply() to answer the caller.",
	.tp_basicsize = sizeof(ResponseHandler),
	.tp_flags = Py_TPFLAGS_DEFAULT | Py_TPFLAGS_HAVE_GC,
	.tp_new = ResponseHandler_new,
	.tp_dealloc = (destructor)ResponseHandler_dealloc,
	.tp_traverse = (traverseproc)ResponseHandler_traverse,
	.tp_clear = (inquiry)ResponseHandler_clear,
	.tp_methods = ResponseHandler_methods,
};

/* ------------------------------------------------------------------ */
/* Module                                                              */
/* ------------------------------------------------------------------ */

static PyObject *new_exception(PyObject *m, const char *name, PyObject *bases, const char *doc)
{
	char full[96];
	snprintf(full, sizeof(full), "pyubus.%s", name);
	PyObject *exc = PyErr_NewExceptionWithDoc(full, doc, bases, NULL);
	Py_DECREF(bases);
	if (!exc || PyModule_AddObjectRef(m, name, exc) < 0) {
		Py_XDECREF(exc);
		return NULL;
	}
	return exc;
}

static int add_exceptions(PyObject *m)
{
	if (!(UbusError = new_exception(m, "UbusError", Py_BuildValue("(O)", PyExc_RuntimeError),
					"Base class for ubus errors; .code is the ubus status.")))
		return -1;
#define SUB(var, name, base, doc)                                                        \
	if (!(var = new_exception(m, name,                                               \
				  base ? Py_BuildValue("(OO)", UbusError, base)          \
				       : Py_BuildValue("(O)", UbusError), doc)))         \
		return -1;
	SUB(UbusConnectionError, "UbusConnectionError", PyExc_ConnectionError,
	    "Not connected, or the connection to ubusd failed.");
	SUB(UbusTimeoutError, "UbusTimeoutError", PyExc_TimeoutError, "The request timed out.");
	SUB(UbusNotFoundError, "UbusNotFoundError", NULL, "Object (or data) not found.");
	SUB(UbusPermissionError, "UbusPermissionError", PyExc_PermissionError, "Access denied by ACL.");
	SUB(UbusInvalidArgumentError, "UbusInvalidArgumentError", PyExc_ValueError,
	    "Invalid argument or command.");
#undef SUB
	if (!(UbusMethodNotFoundError = new_exception(m, "UbusMethodNotFoundError",
						      Py_BuildValue("(O)", UbusNotFoundError),
						      "Method not found on the object.")))
		return -1;
	return 0;
}

static int add_constants(PyObject *m)
{
	static const struct { const char *name; long v; } c[] = {
		{ "BLOBMSG_TYPE_UNSPEC", BLOBMSG_TYPE_UNSPEC },
		{ "BLOBMSG_TYPE_ARRAY", BLOBMSG_TYPE_ARRAY },
		{ "BLOBMSG_TYPE_TABLE", BLOBMSG_TYPE_TABLE },
		{ "BLOBMSG_TYPE_STRING", BLOBMSG_TYPE_STRING },
		{ "BLOBMSG_TYPE_INT64", BLOBMSG_TYPE_INT64 },
		{ "BLOBMSG_TYPE_INT32", BLOBMSG_TYPE_INT32 },
		{ "BLOBMSG_TYPE_INT16", BLOBMSG_TYPE_INT16 },
		{ "BLOBMSG_TYPE_INT8", BLOBMSG_TYPE_INT8 },
		{ "BLOBMSG_TYPE_BOOL", BLOBMSG_TYPE_BOOL },
		{ "BLOBMSG_TYPE_DOUBLE", BLOBMSG_TYPE_DOUBLE },
		{ "STATUS_OK", UBUS_STATUS_OK },
		{ "STATUS_INVALID_COMMAND", UBUS_STATUS_INVALID_COMMAND },
		{ "STATUS_INVALID_ARGUMENT", UBUS_STATUS_INVALID_ARGUMENT },
		{ "STATUS_METHOD_NOT_FOUND", UBUS_STATUS_METHOD_NOT_FOUND },
		{ "STATUS_NOT_FOUND", UBUS_STATUS_NOT_FOUND },
		{ "STATUS_NO_DATA", UBUS_STATUS_NO_DATA },
		{ "STATUS_PERMISSION_DENIED", UBUS_STATUS_PERMISSION_DENIED },
		{ "STATUS_TIMEOUT", UBUS_STATUS_TIMEOUT },
		{ "STATUS_NOT_SUPPORTED", UBUS_STATUS_NOT_SUPPORTED },
		{ "STATUS_UNKNOWN_ERROR", UBUS_STATUS_UNKNOWN_ERROR },
		{ "STATUS_CONNECTION_FAILED", UBUS_STATUS_CONNECTION_FAILED },
		{ "DEFAULT_TIMEOUT", DEFAULT_TIMEOUT_MS },
	};
	for (size_t i = 0; i < sizeof(c) / sizeof(c[0]); i++)
		if (PyModule_AddIntConstant(m, c[i].name, c[i].v) < 0)
			return -1;
	return PyModule_AddStringConstant(m, "DEFAULT_SOCKET", UBUS_UNIX_SOCKET);
}

static struct PyModuleDef ubus_module = {
	PyModuleDef_HEAD_INIT,
	.m_name = "pyubus._ubus",
	.m_doc = "Native libubus bindings.",
	.m_size = -1,
};

PyMODINIT_FUNC PyInit__ubus(void)
{
	PyObject *m;
	pthread_mutexattr_t attr;

	pthread_mutexattr_init(&attr);
	pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
	pthread_mutex_init(&libubus_lock, &attr);
	pthread_mutexattr_destroy(&attr);

	if (PyType_Ready(&ConnectionType) < 0 || PyType_Ready(&ResponseHandlerType) < 0)
		return NULL;
	if (!(m = PyModule_Create(&ubus_module)))
		return NULL;
	if (PyModule_AddObjectRef(m, "Connection", (PyObject *)&ConnectionType) < 0 ||
	    PyModule_AddObjectRef(m, "ResponseHandler", (PyObject *)&ResponseHandlerType) < 0 ||
	    add_exceptions(m) < 0 || add_constants(m) < 0) {
		Py_DECREF(m);
		return NULL;
	}
	return m;
}
