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
 * Source layout (one extension, pyubus._ubus):
 *   helpers.c     time, locks, wakeup, reply vectors, status -> exception
 *   convert.c     Python <-> blobmsg
 *   loop.c        work queue, dispatch, loop()
 *   connection.c  Connection type, lifecycle, properties
 *   call.c        call(), call_one(), objects()
 *   events.c      send(), listen(), unlisten()
 *   objects.c     add(), remove(), ResponseHandler
 *   subscribe.c   subscribe(), unsubscribe(), notify()
 *   module.c      module init, exceptions, constants
 * Functions used by more than one file are declared at the end of this header;
 * everything else stays static. Only PyInit__ubus is exported.
 *
 * SPDX-License-Identifier: MIT
 */
#ifndef PYUBUS_UBUS_H
#define PYUBUS_UBUS_H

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

extern PyObject *UbusError;
extern PyObject *UbusConnectionError;
extern PyObject *UbusTimeoutError;
extern PyObject *UbusNotFoundError;
extern PyObject *UbusMethodNotFoundError;
extern PyObject *UbusInvalidArgumentError;
extern PyObject *UbusPermissionError;

extern PyTypeObject ConnectionType;
extern PyTypeObject ResponseHandlerType;

/* One blob_buf per thread for outgoing messages; reused across calls. */
extern __thread struct blob_buf tls_buf;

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

/* subscribe(): one per call; one sub_target (libubus subscriber) per matched object */
struct subscription {
	struct list_head list;
	Connection *conn;
	char *pattern;
	int is_pattern;
	PyObject *callback;
	struct ubus_event_handler add_ev; /* "ubus.object.add" */
	struct list_head targets;
};

struct sub_target {
	struct list_head list;
	struct subscription *sub;
	struct ubus_subscriber s;
	char *path;
	uint32_t id; /* 0 while the object does not exist */
};

enum { ITEM_EVENT, ITEM_INVOKE, ITEM_NOTIFY };

struct work_item {
	struct list_head list;
	int kind;
	unsigned int gen;
	struct listener *listener;    /* ITEM_EVENT */
	struct server_object *sobj;   /* ITEM_INVOKE */
	struct subscription *sub;     /* ITEM_NOTIFY */
	char *path;                   /* ITEM_NOTIFY: object name */
	int method_idx;
	struct ubus_request_data dreq;
	char *name;                   /* event name / notification type */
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
	struct list_head subs;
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

/* Shared functions, by the file that defines them. */

/* helpers.c */
extern pthread_mutex_t libubus_lock;
int64_t now_ms(void);
void conn_lock(Connection *c);
void conn_unlock(Connection *c);
void lib_lock(void);
void lib_unlock(void);
void conn_wake(Connection *c);
void blob_vec_push(struct blob_vec *bv, struct blob_attr *msg, const char *name);
void blob_vec_free(struct blob_vec *bv);
PyObject *raise_status(int status, const char *fmt, ...);
PyObject *raise_not_connected(void);

/* convert.c */
int build_message(struct blob_buf *b, PyObject *data, const char *what);
PyObject *decode_str(const char *s, size_t len);
PyObject *blob_list_to_dict(struct blob_attr *data, unsigned int len);
PyObject *message_to_dict(struct blob_attr *msg);

/* loop.c */
void item_free(struct work_item *it);
void queue_push(Connection *c, struct work_item *it);
void queue_purge(Connection *c, const void *owner);
void listener_cb(struct ubus_context *ctx, struct ubus_event_handler *ev,
	const char *type, struct blob_attr *msg);
int method_cb(struct ubus_context *ctx, struct ubus_object *obj,
	struct ubus_request_data *req, const char *method,
	struct blob_attr *msg);
void connection_lost_cb(struct ubus_context *ctx);
PyObject *Connection_loop(Connection *c, PyObject *args, PyObject *kwds);

/* connection.c */
void note_eof(Connection *c);
int conn_reconnect(Connection *c);
int conn_ensure(Connection *c);
void listener_free(struct listener *l);
void sobj_free(struct server_object *so);

/* call.c */
int parse_timeout(PyObject *o, int def, int *out);
PyObject *Connection_call(Connection *c, PyObject *args, PyObject *kwds);
PyObject *Connection_call_one(Connection *c, PyObject *args, PyObject *kwds);
PyObject *Connection_objects(Connection *c, PyObject *args, PyObject *kwds);

/* events.c */
PyObject *Connection_send(Connection *c, PyObject *args, PyObject *kwds);
PyObject *Connection_listen(Connection *c, PyObject *args);
PyObject *Connection_unlisten(Connection *c, PyObject *args, PyObject *kwds);

/* objects.c */
PyObject *Connection_add(Connection *c, PyObject *args, PyObject *kwds);
PyObject *Connection_remove(Connection *c, PyObject *args, PyObject *kwds);

/* subscribe.c */
void subs_refresh(Connection *c);
void subs_free_all(Connection *c, PyObject *drop);
PyObject *Connection_subscribe(Connection *c, PyObject *args, PyObject *kwds);
PyObject *Connection_unsubscribe(Connection *c, PyObject *args, PyObject *kwds);
PyObject *Connection_notify(Connection *c, PyObject *args, PyObject *kwds);

#endif
