/* pyubus._ubus: small helpers: time, locks, wakeup, reply vectors, status -> exception. SPDX-License-Identifier: MIT */
#include "_ubus.h"

/* One blob_buf per thread for outgoing messages; reused across calls. */
__thread struct blob_buf tls_buf;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

int64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Lock without ever blocking while holding the GIL. */
void conn_lock(Connection *c)
{
	if (pthread_mutex_trylock(&c->lock) == 0)
		return;
	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	Py_END_ALLOW_THREADS
}

void conn_unlock(Connection *c)
{
	pthread_mutex_unlock(&c->lock);
}

/* Process-wide libubus lock (see top of file). */
pthread_mutex_t libubus_lock;

void lib_lock(void)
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

void lib_unlock(void)
{
	pthread_mutex_unlock(&libubus_lock);
}

void conn_wake(Connection *c)
{
	uint64_t one = 1;
	if (c->wake_fd >= 0 && write(c->wake_fd, &one, sizeof(one)) < 0) {
		/* counter saturated or closed: a wakeup is already pending */
	}
}

void blob_vec_push(struct blob_vec *bv, struct blob_attr *msg, const char *name)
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

void blob_vec_free(struct blob_vec *bv)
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
PyObject *raise_status(int status, const char *fmt, ...)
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

PyObject *raise_not_connected(void)
{
	return raise_status(UBUS_STATUS_CONNECTION_FAILED, "Not connected to ubus");
}
