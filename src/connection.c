/* pyubus._ubus: Connection type: state, lifecycle, connect/close, properties. SPDX-License-Identifier: MIT */
#include "_ubus.h"

/* ------------------------------------------------------------------ */
/* Connection state (called with the mutex held, GIL released)         */
/* ------------------------------------------------------------------ */

void note_eof(Connection *c)
{
	if (c->ctx && c->ctx->sock.eof)
		c->lost = 1;
}

int conn_reconnect(Connection *c)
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
	subs_refresh(c);
	lib_unlock();
	c->lost = 0;
	c->gen++;
	return UBUS_STATUS_OK;
}

/* Make sure the socket is usable before sending a request, so a request is
 * never written to a socket ubusd already closed. */
int conn_ensure(Connection *c)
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
/* Connection lifecycle                                                */
/* ------------------------------------------------------------------ */

void listener_free(struct listener *l)
{
	free(l->pattern);
	free(l);
}

void sobj_free(struct server_object *so)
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
	subs_free_all(c, drop);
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
	INIT_LIST_HEAD(&c->subs);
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
	struct subscription *sub;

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
	list_for_each_entry(sub, &c->subs, list) {
		int r = sub->callback ? visit(sub->callback, arg) : 0;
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
	  "reconnect()\n\nReconnect now, restoring objects, listeners and subscriptions." },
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
	{ "subscribe", (PyCFunction)(void (*)(void))Connection_subscribe, METH_VARARGS | METH_KEYWORDS,
	  "subscribe(object, callback) -> int\n\n"
	  "Receive notifications of object (a name or a glob pattern such as 'hostapd.*'):\n"
	  "callback(object, type, data). Objects that appear later or restart are\n"
	  "subscribed automatically. Returns how many objects match now." },
	{ "unsubscribe", (PyCFunction)(void (*)(void))Connection_unsubscribe, METH_VARARGS | METH_KEYWORDS,
	  "unsubscribe(object, callback=None) -> int\n\nRemove subscriptions; returns how many." },
	{ "notify", (PyCFunction)(void (*)(void))Connection_notify, METH_VARARGS | METH_KEYWORDS,
	  "notify(object, type, data=None)\n\n"
	  "Send a notification to the subscribers of an object added with add()." },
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

PyTypeObject ConnectionType = {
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
