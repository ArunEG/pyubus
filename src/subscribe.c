/* pyubus._ubus: subscribe(), unsubscribe(), notify(). SPDX-License-Identifier: MIT */
#include "_ubus.h"

#include <fnmatch.h>

/*
 * ubusd forwards a notification with the sender's client id, not its object,
 * so one libubus subscriber cannot tell two objects apart. Each matched object
 * gets its own subscriber (struct sub_target), which knows the object's name.
 * New and restarted objects are found through the "ubus.object.add" event,
 * and conn_reconnect() rescans after a reconnect. Everything below runs with
 * the connection mutex and the libubus lock held, GIL released, except the
 * Connection_* entry points.
 */

static int sub_match(struct subscription *sub, const char *path)
{
	if (!path)
		return 0;
	return sub->is_pattern ? fnmatch(sub->pattern, path, 0) == 0 : !strcmp(sub->pattern, path);
}

static int target_notify_cb(struct ubus_context *ctx, struct ubus_object *obj,
			    struct ubus_request_data *req, const char *method,
			    struct blob_attr *msg)
{
	struct ubus_subscriber *s = container_of(obj, struct ubus_subscriber, obj);
	struct sub_target *t = container_of(s, struct sub_target, s);
	struct work_item *it = calloc(1, sizeof(*it));

	if (!it)
		return UBUS_STATUS_OK;
	it->kind = ITEM_NOTIFY;
	it->sub = t->sub;
	it->gen = t->sub->conn->gen;
	it->path = strdup(t->path);
	it->name = strdup(method ? method : "");
	it->msg = msg ? blob_memdup(msg) : NULL;
	if (!it->path || !it->name || (msg && !it->msg)) {
		item_free(it);
		return UBUS_STATUS_OK;
	}
	queue_push(t->sub->conn, it);
	return UBUS_STATUS_OK;
}

static void target_remove_cb(struct ubus_context *ctx, struct ubus_subscriber *s, uint32_t id)
{
	struct sub_target *t = container_of(s, struct sub_target, s);

	if (t->id == id)
		t->id = 0; /* object gone; re-subscribed when it is added again */
}

/* Subscribe sub to object (path, id); one subscriber per object name. */
static int target_attach(struct subscription *sub, const char *path, uint32_t id)
{
	struct ubus_context *ctx = sub->conn->ctx;
	struct sub_target *t;
	int st;

	list_for_each_entry(t, &sub->targets, list)
		if (!strcmp(t->path, path))
			goto found;

	t = calloc(1, sizeof(*t));
	if (!t || !(t->path = strdup(path))) {
		free(t);
		return UBUS_STATUS_UNKNOWN_ERROR;
	}
	t->sub = sub;
	t->s.cb = target_notify_cb;
	t->s.remove_cb = target_remove_cb;
	st = ubus_register_subscriber(ctx, &t->s);
	if (st != UBUS_STATUS_OK) {
		free(t->path);
		free(t);
		return st;
	}
	list_add_tail(&t->list, &sub->targets);
found:
	if (t->id == id)
		return UBUS_STATUS_OK;
	st = ubus_subscribe(ctx, &t->s, id);
	if (st == UBUS_STATUS_OK)
		t->id = id;
	return st;
}

struct scan {
	struct subscription *sub;
	int matched;
};

static void scan_cb(struct ubus_context *ctx, struct ubus_object_data *obj, void *priv)
{
	struct scan *sc = priv;

	if (sub_match(sc->sub, obj->path) && target_attach(sc->sub, obj->path, obj->id) == UBUS_STATUS_OK)
		sc->matched++;
}

/* Subscribe to every object that matches now; returns how many. */
static int sub_scan(struct subscription *sub)
{
	struct scan sc = { .sub = sub };

	ubus_lookup(sub->conn->ctx, sub->is_pattern ? NULL : sub->pattern, scan_cb, &sc);
	return sc.matched;
}

static void object_added_cb(struct ubus_context *ctx, struct ubus_event_handler *ev,
			    const char *type, struct blob_attr *msg)
{
	enum { A_ID, A_PATH, __A_MAX };
	static const struct blobmsg_policy policy[__A_MAX] = {
		[A_ID] = { .name = "id", .type = BLOBMSG_TYPE_INT32 },
		[A_PATH] = { .name = "path", .type = BLOBMSG_TYPE_STRING },
	};
	struct subscription *sub = container_of(ev, struct subscription, add_ev);
	struct blob_attr *tb[__A_MAX];

	if (!msg)
		return;
	blobmsg_parse(policy, __A_MAX, tb, blob_data(msg), blob_len(msg));
	if (tb[A_ID] && tb[A_PATH] && sub_match(sub, blobmsg_get_string(tb[A_PATH])))
		target_attach(sub, blobmsg_get_string(tb[A_PATH]), blobmsg_get_u32(tb[A_ID]));
}

/* After ubus_reconnect: objects (our subscribers too) are re-added by
 * libubus, but ubusd forgot the subscriptions and the event pattern. */
void subs_refresh(Connection *c)
{
	struct subscription *sub;
	struct sub_target *t;

	list_for_each_entry(sub, &c->subs, list) {
		ubus_register_event_handler(c->ctx, &sub->add_ev, "ubus.object.add");
		list_for_each_entry(t, &sub->targets, list)
			t->id = 0;
		sub_scan(sub);
	}
}

static void sub_free(struct subscription *sub)
{
	struct sub_target *t, *tmp;

	list_for_each_entry_safe(t, tmp, &sub->targets, list) {
		list_del(&t->list);
		free(t->path);
		free(t);
	}
	free(sub->pattern);
	free(sub);
}

/* Remove sub from ubusd (if connected) and the queue; caller drops the callback. */
static void sub_teardown(Connection *c, struct subscription *sub)
{
	struct sub_target *t;

	if (c->ctx) {
		lib_lock();
		ubus_unregister_event_handler(c->ctx, &sub->add_ev);
		list_for_each_entry(t, &sub->targets, list)
			ubus_unregister_subscriber(c->ctx, &t->s);
		lib_unlock();
	}
	queue_purge(c, sub);
	list_del(&sub->list);
}

/* conn_close_locked: the context is already freed. */
void subs_free_all(Connection *c, PyObject *drop)
{
	struct subscription *sub, *tmp;

	list_for_each_entry_safe(sub, tmp, &c->subs, list) {
		list_del(&sub->list);
		if (drop && sub->callback)
			PyList_Append(drop, sub->callback);
		Py_XDECREF(sub->callback);
		sub_free(sub);
	}
}

PyObject *Connection_subscribe(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "object", "callback", NULL };
	const char *pattern;
	PyObject *callback;
	struct subscription *sub;
	int st, matched = 0, registered = 0;

	if (!c->ctx)
		return raise_not_connected();
	if (!PyArg_ParseTupleAndKeywords(args, kwds, "sO", kwlist, &pattern, &callback))
		return NULL;
	if (!PyCallable_Check(callback)) {
		PyErr_SetString(PyExc_TypeError, "callback must be callable");
		return NULL;
	}
	sub = calloc(1, sizeof(*sub));
	if (!sub || !(sub->pattern = strdup(pattern))) {
		free(sub);
		return PyErr_NoMemory();
	}
	INIT_LIST_HEAD(&sub->targets);
	sub->conn = c;
	sub->is_pattern = strpbrk(pattern, "*?[") != NULL;
	sub->add_ev.cb = object_added_cb;
	Py_INCREF(callback);
	sub->callback = callback;

	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	st = conn_ensure(c);
	if (st == UBUS_STATUS_OK) {
		lib_lock();
		/* event first, then the scan: an object added in between is not missed */
		st = ubus_register_event_handler(c->ctx, &sub->add_ev, "ubus.object.add");
		if (st == UBUS_STATUS_OK) {
			registered = 1;
			list_add_tail(&sub->list, &c->subs);
			matched = sub_scan(sub);
		}
		lib_unlock();
		note_eof(c);
	}
	if (st != UBUS_STATUS_OK && registered)
		sub_teardown(c, sub);
	pthread_mutex_unlock(&c->lock);
	Py_END_ALLOW_THREADS

	if (st != UBUS_STATUS_OK) {
		Py_DECREF(sub->callback);
		sub_free(sub);
		return raise_status(st, "ubus subscribe %s failed: %s", pattern, ubus_strerror(st));
	}
	return PyLong_FromLong(matched);
}

PyObject *Connection_unsubscribe(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "object", "callback", NULL };
	const char *pattern;
	PyObject *callback = NULL, *drop;
	struct subscription *sub, *tmp;
	long removed = 0;

	if (!PyArg_ParseTupleAndKeywords(args, kwds, "s|O", kwlist, &pattern, &callback))
		return NULL;
	if (callback == Py_None)
		callback = NULL;
	if (!(drop = PyList_New(0)))
		return NULL;

	conn_lock(c);
	list_for_each_entry_safe(sub, tmp, &c->subs, list) {
		if (strcmp(sub->pattern, pattern) || (callback && sub->callback != callback))
			continue;
		sub_teardown(c, sub);
		if (PyList_Append(drop, sub->callback) < 0)
			PyErr_Clear();
		Py_DECREF(sub->callback);
		sub_free(sub);
		removed++;
	}
	if (c->ctx)
		note_eof(c);
	conn_unlock(c);
	Py_DECREF(drop);
	return PyLong_FromLong(removed);
}

PyObject *Connection_notify(Connection *c, PyObject *args, PyObject *kwds)
{
	static char *kwlist[] = { "object", "type", "data", NULL };
	const char *name, *type;
	PyObject *data = NULL;
	struct server_object *so;
	int st = UBUS_STATUS_NOT_FOUND;

	if (!c->ctx)
		return raise_not_connected();
	if (!PyArg_ParseTupleAndKeywords(args, kwds, "ss|O", kwlist, &name, &type, &data))
		return NULL;
	if (build_message(&tls_buf, data, "data") < 0)
		return NULL;

	Py_BEGIN_ALLOW_THREADS
	pthread_mutex_lock(&c->lock);
	list_for_each_entry(so, &c->sobjs, list) {
		if (strcmp(so->name, name))
			continue;
		st = conn_ensure(c);
		if (st == UBUS_STATUS_OK) {
			lib_lock();
			st = ubus_notify(c->ctx, &so->obj, type, tls_buf.head, -1);
			lib_unlock();
			note_eof(c);
		}
		break;
	}
	pthread_mutex_unlock(&c->lock);
	Py_END_ALLOW_THREADS

	if (st == UBUS_STATUS_NOT_FOUND)
		return raise_status(st, "ubus notify %s failed: object not added by this connection", name);
	if (st != UBUS_STATUS_OK)
		return raise_status(st, "ubus notify %s failed: %s", name, ubus_strerror(st));
	Py_RETURN_NONE;
}
