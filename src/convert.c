/* pyubus._ubus: Python <-> blobmsg conversion. SPDX-License-Identifier: MIT */
#include "_ubus.h"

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
int build_message(struct blob_buf *b, PyObject *data, const char *what)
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

PyObject *decode_str(const char *s, size_t len)
{
	return PyUnicode_DecodeUTF8(s, len, "surrogateescape");
}

static PyObject *blob_value(struct blob_attr *attr);

PyObject *blob_list_to_dict(struct blob_attr *data, unsigned int len)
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
PyObject *message_to_dict(struct blob_attr *msg)
{
	if (!msg)
		return PyDict_New();
	return blob_list_to_dict(blob_data(msg), blob_len(msg));
}
