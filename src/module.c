/* pyubus._ubus: module init: exceptions, constants, shared globals. SPDX-License-Identifier: MIT */
#include "_ubus.h"

PyObject *UbusError;
PyObject *UbusConnectionError;
PyObject *UbusTimeoutError;
PyObject *UbusNotFoundError;
PyObject *UbusMethodNotFoundError;
PyObject *UbusInvalidArgumentError;
PyObject *UbusPermissionError;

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
