/* pyubus._ubus: add(), remove(), ResponseHandler. SPDX-License-Identifier: MIT */
#include "_ubus.h"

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

PyObject *Connection_add(Connection *c, PyObject *args, PyObject *kwds)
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

PyObject *Connection_remove(Connection *c, PyObject *args, PyObject *kwds)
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

PyTypeObject ResponseHandlerType = {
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
