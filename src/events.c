/* pyubus._ubus: send(), listen(), unlisten(). SPDX-License-Identifier: MIT */
#include "_ubus.h"

PyObject *Connection_send(Connection *c, PyObject *args, PyObject *kwds)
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

PyObject *Connection_listen(Connection *c, PyObject *args)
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

PyObject *Connection_unlisten(Connection *c, PyObject *args, PyObject *kwds)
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
