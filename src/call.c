/* pyubus._ubus: call(), call_one(), objects(). SPDX-License-Identifier: MIT */
#include "_ubus.h"

/* Parse a call timeout the way python3-ubus does: int >= 0, ms. */
int parse_timeout(PyObject *o, int def, int *out)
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

PyObject *Connection_call(Connection *c, PyObject *args, PyObject *kwds)
{
	struct blob_vec bv = { 0 };
	PyObject *res;

	if (do_call(c, args, kwds, &bv) < 0)
		return NULL;
	res = replies_to_list(&bv);
	blob_vec_free(&bv);
	return res;
}

PyObject *Connection_call_one(Connection *c, PyObject *args, PyObject *kwds)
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

PyObject *Connection_objects(Connection *c, PyObject *args, PyObject *kwds)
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
