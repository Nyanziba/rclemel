/* rclemela C shim: data structures and the wake protocol.
 *
 * The Emela side (src/rcl.emel) sees only boundary types: Int64 handles, Int statuses, Bytes, and
 * one opaque `Context`. Everything about threads lives here.
 *
 * ==== Who runs where ====
 *
 *   runtime thread  the Emela runtime's one thread. Every rclem_* external runs here: entity
 *                   open/close, the synchronous data plane (take/publish/...), and the one
 *                   suspending function rclem_slot_park (plus its siblings context_park and
 *                   slot_park_server). Also em_after / em_on_readable / em_on_cancel callbacks.
 *   DDS threads     Fast DDS listener threads. They call on_rmw_event (rmw on-new-data callback)
 *                   while holding an rmw mutex. It only signals: rclem_notify. No take, no setter,
 *                   no Emela, no lock but `calls_lock` of a client (taken after the rmw mutex).
 *   wait thread     WaitSet executor (or Events fallback for RCL_RET_UNSUPPORTED). Owns the
 *                   context's one rcl_wait_set_t; only it calls rcl_wait. Signals with rclem_notify.
 *   signal relay    One per process. The SIGINT/SIGTERM handler writes a byte to a pipe (async-
 *                   signal-safe); the relay thread reads it and calls rclem_request_shutdown on every
 *                   live context. A second signal while shutting down restores SIG_DFL and re-raises.
 *
 * ==== The wake word (rclem_waiter) ====
 *
 * Every place a task can wait has one rclem_waiter: a slot (subscription, service, timer, QoS
 * event), each pending client call, the server-availability wait of a client, and the context's
 * shutdown wait.
 *
 *   task     _Atomic(em_task *): the parked task, or NULL. Whoever moves it from non-NULL to NULL
 *            (exchange or compare-exchange) completes it, exactly once. Nobody else touches it.
 *   pending  _Atomic int: a notification arrived while no task was parked. Consumed by park.
 *
 * notify (any thread):           pending = 1; t = xchg(task, NULL); if t: em_complete_int(t, OK)
 * park (runtime thread, task T):
 *   1. closed (slot closed or context shut down)   -> complete T in-call with SHUTDOWN
 *   2. xchg(pending, 0) == 1                        -> complete T in-call with OK (spurious ok)
 *   3. arming = T; em_after(KEEPALIVE, T); em_on_readable(timer fd, T) for an Events timer;
 *      em_on_cancel(T, cancel_cb)                   (all registrations BEFORE T is published, so no
 *                                                    other thread can have completed T yet)
 *   4. if cancel_cb ran on the spot (T already cancelled) -> complete T with CANCELLED
 *      (a server wait that another task already holds: this task polls on its own instead, see
 *      "server wait")
 *   5. CAS(task, NULL -> T); failure = a second task waiting on the same entity -> defect
 *   6. arm the readiness source: WaitSet: watched = 1 and trigger the wait set's guard condition
 *   7. recheck: if pending or closed now, CAS(task, T -> NULL); if that wins, complete T in-call
 * cancel_cb (runtime thread):    cancelled = 1; CAS(task, T -> NULL) wins -> complete T with
 *                                CANCELLED; loses -> a notifier owns T and completes it (the
 *                                runtime discards the value). A cancelled client call is freed by
 *                                the next send or drain, and its response dropped.
 * shutdown (any thread):         closed = 1 on every slot; xchg(task, NULL) -> SHUTDOWN, for every
 *                                waiter (calls too); trigger the wait set's guard condition
 *
 * yield (burst cap, runtime thread): a subscription or service take that has returned RCLEM_BURST
 *   samples in a row since the queue was last empty returns EMPTY once (rclem_slot_take with capped,
 *   which only the suspending loops pass) and marks the slot; the park that follows registers only
 *   em_after(0, complete OK) and publishes nothing, so the fiber resumes after one turn of the event
 *   loop, in which timers, fds and completions from other threads run. Its next take finds the
 *   samples. Notify, cancel and shutdown leave that task alone: they take effect at the next take.
 *
 * Exactly once: a parked task is completed only by the single winner of a CAS/xchg on `task`;
 * an unpublished task (steps 1-4, and yield) is completed only by park itself. Lost wake-ups are impossible:
 * a notifier always sets `pending` before looking at `task`, and park looks at `pending` again
 * after publishing (step 7). Spurious wake-ups are allowed: callers take until empty (counts from
 * rmw are ignored, they are hints).
 * Keepalive: a task held by a foreign thread keeps the launch alive only through a registration,
 * so step 3 always registers em_after(KEEPALIVE_MS). Completion removes it.
 *
 * ==== Per event kind ====
 *
 * subscription  Events: rcl_subscription_set_on_new_message_callback(on_rmw_event, handle) set
 *               after the slot is complete (it may fire synchronously, on the runtime thread,
 *               inside the setter: that only sets `pending`). WaitSet: in the wait set while
 *               watched; ready -> watched = 0, notify. Data: rclem_slot_take = one
 *               rcl_take_serialized_message into a malloc'd buffer handed to Emela as em_bytes.
 * service       Same readiness (rcl_service_set_on_new_request_callback). Data: rcl_take_request
 *               into a struct allocated with introspection size_of/init, rmw_serialize to CDR,
 *               returned as [n][request header (gid, sequence)][CDR]. The header round-trips
 *               through Emela, so C keeps no table of pending requests.
 * client        Readiness wakes every parked call (under calls_lock). The first to run drains
 *               every available response in rclem_slot_take_response (rcl_take_response, no lock
 *               held while calling rcl), files each under its sequence number, and completes the
 *               calls whose responses arrived; the others find nothing and park again. Waking one
 *               call is not enough: it may be interrupted before it runs (the runtime discards its
 *               completion), and then nobody drains. WaitSet: a call that parks again watches the
 *               client again, and so does a take that leaves calls parked (the wait thread stopped
 *               watching when it woke them). A cancelled call is freed by the next send or drain;
 *               its response, if it comes, matches no call and is dropped. A call whose request
 *               could not be sent is freed at once.
 * timer         Events: a timerfd (CLOCK_MONOTONIC, the clock of RCL_STEADY_TIME) armed with
 *               rcl_timer_get_time_until_next_call in ns, or disarmed while the timer is cancelled.
 *               park registers em_on_readable on it; the callback checks rcl_timer_is_ready
 *               (re-arms when a reset moved the deadline) and claims the task. cancel and reset
 *               re-arm the fd, so a parked task follows the new deadline. No thread.
 *               WaitSet: rcl timer in the wait set while watched. Data: rclem_slot_timer_fire calls
 *               rcl_timer_call_with_info on the runtime thread, never on another thread.
 * qos event     A slot of its own per (publisher or subscription, event kind), holding one
 *               rcl_event_t. Events: rcl_event_set_callback(on_rmw_event, handle). WaitSet: in the
 *               wait set for as long as it is open, watched or not. rmw_fastrtps puts the event's
 *               status on the parent's one StatusCondition, which rcl_wait also waits on for the
 *               parent, so a changed status nobody takes would make every rcl_wait that holds the
 *               parent return at once; the event callback does not help, because rcl_event_init has
 *               already enabled the status there, and a status reported through the callback stays
 *               changed. Ready -> the wait thread takes it (rcl_take_event under ws_lock, so no
 *               closer can finalize it: closers wait in ws_leave) into event_stash under the slot's
 *               calls_lock, then notifies; rclem_slot_take_event reads the stash. rcl_event_fini
 *               does not disable the status either, so an event outlives its watcher (event_kept)
 *               until its publisher or subscription or their node closes, and the next watcher of
 *               that kind takes it over. The same StatusCondition also carries the subscription's
 *               data_available: with the subscription unwatched and data unread, rcl_wait returns
 *               at once with nothing ready. After such a return, the events of unwatched
 *               subscriptions sit out of the wait set for EVENT_POLL_MS and are then taken by
 *               polling, so such an event arrives up to EVENT_POLL_MS late. A writer has no
 *               data_available, so a publisher's events never sit out. If a second wait in that
 *               window also returns with nothing ready, the rest of the window waits on the guard
 *               condition and timers only, so no other cause can spin the wait thread past it.
 *               Data: the kind's current totals (the total, or the alive and not alive counts;
 *               one rcl_take_event under Events), copied to event_fields (getter
 *               rclem_slot_event_field) with the change since the totals last reported for this
 *               kind. Those are kept on the parent (events_seen), so a watcher opened again does
 *               not report what an earlier one did.
 *               rmw's change counts are not used: rmw_fastrtps calls a callback being registered
 *               for a pending change and then clears the counts, so the first take would see none.
 *               rmw keeps one callback per entity and kind, so a second watcher of the same kind
 *               is refused (events[] of the parent). Unchanged totals are EMPTY, so the
 *               take-then-wait loop cannot spin on an RMW that reports "taken" with nothing new.
 * guard         No readiness source: rclem_slot_trigger sets `triggered` and notifies. The waiting
 *               loop clears `triggered` (rclem_slot_take_trigger) before it parks, so `pending`
 *               stays a hint, as for the other kinds. No rcl guard condition: nothing else waits on
 *               it, and the wake word already does what one would.
 * server wait   em_after polling every SERVER_POLL_MS of rcl_service_server_is_available. The first
 *               task parks on server_wake (shutdown completes it at once); a task that comes while
 *               another waits polls on its own (park_polling), sees closed within a poll, and a
 *               cancel completes it.
 * shutdown wait the context's own waiter; completed by rclem_request_shutdown. Further waiting tasks
 *               poll ctx->shutdown every SERVER_POLL_MS (park_polling).
 *
 * ==== Lifetimes ====
 *
 * Slots live in a process-wide table of chunks that are never freed while the process runs; a
 * handle is (generation << 32) | (index + 1). rmw callbacks get the handle as user_data, not a
 * pointer. A callback counts itself in the slot's cb_busy (the slot memory is never freed, so this
 * is safe for any handle), then acts only if the handle is current and the slot not closed. Close
 * sets closed and waits for cb_busy to reach 0, so no callback touches an entity after its close
 * returns, even under an RMW that may still be inside the callback when the setter returns (both
 * sides are seq_cst: either the callback sees closed, or close sees it counted). Taken from
 * candidate A. Close order: clear the rmw callback (setter with NULL), leave the wait set (and wait
 * until the wait thread is out of rcl_wait), complete any parked task with SHUTDOWN and set closed,
 * wait for cb_busy == 0, rcl_*_fini, bump the generation, free. Emela's with nesting guarantees entities close before their node, and
 * nodes before the context. rcl needs each rcl_event_t finalized before its publisher or
 * subscription, so closing one first closes its live event slots (events[], kept ones too);
 * node_close is then correct in any table order.
 * context_close joins the threads, then rcl_shutdown, rcl_context_fini.
 * Entities opened by value (the Ros layer) may outlive their with when a run ends early: node_close
 * closes every entity still open in the node before rcl_node_fini. A park on a stale handle means
 * the entity was closed by another task before the park, and completes with SHUTDOWN, as a close
 * during the park does.
 *
 * Locks, in order: rmw listener mutex -> calls_lock -> em_inbox_lock (inside em_complete_*);
 * em_inbox_lock is a leaf (the runtime calls nothing and takes no lock under it), and no shim lock a
 * DDS thread takes (calls_lock) is held across an rcl call that may take an rmw mutex, so the DDS
 * thread cannot close a cycle through us. ws_lock, which only the runtime and wait threads take, is
 * held across the wait thread's rcl_take_event. (rmw_fastrtps has a cycle of its own between the reader's mutex and the callback mutex; it is
 * there whenever an on-new-data callback is registered, whatever the callback does. See PR #1.)
 * sig.lock -> table.lock -> calls_lock; ws_lock -> calls_lock -> em_inbox_lock. The wait thread
 * holds ws_lock while it builds the wait set and while it takes ready events and notifies, never
 * across rcl_wait. The
 * runtime thread holds ws_lock only to edit membership and for the close handshake (trigger the
 * guard condition, wait on ws_cond until the wait thread is out of rcl_wait), and never holds
 * calls_lock while calling rcl (a DDS thread may hold the listener mutex and want calls_lock).
 *
 * Errors: rcutils' error state is per thread. Every external captures it into thread-local storage
 * at the failing call (rclem_last_error) and resets it. A failed rcl_wait stops the wait thread: it
 * records the text in ws_error, sets ws_failed and wakes every task parked on a member; their next
 * park (and any later park of a wait-set entity) fails with that text, set on the runtime thread.
 * arm_wait_set checks ws_failed under ws_lock, so a park that races the failure still wakes.
 * rclem_context_start releases what it acquired, in reverse order, when a step fails.
 */
#ifndef RCLEM_SHIM_H
#define RCLEM_SHIM_H

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#include <rcl/rcl.h>
#include <rosidl_runtime_c/message_type_support_struct.h>
#include <rosidl_runtime_c/service_type_support_struct.h>
#include <rosidl_typesupport_introspection_c/message_introspection.h>

#include "emela.h"

/* Statuses, mirrored by the consts in rcl.emel. This header is the source of truth. */
typedef enum rclem_status {
  RCLEM_OK = 0,
  RCLEM_SHUTDOWN = 1,
  RCLEM_ERROR = 2,
  RCLEM_CANCELLED = 3, /* only ever completes a cancelled task: the runtime discards it */
  RCLEM_EMPTY = 4,
  RCLEM_FIRED = 5,
  RCLEM_TAKEN = 6, /* rclem_slot_take_event: a status is in event_fields */
} rclem_status;

typedef enum rclem_executor { RCLEM_EVENTS = 0, RCLEM_WAITSET = 1 } rclem_executor;

typedef enum rclem_kind {
  RCLEM_FREE = 0,
  RCLEM_NODE,
  RCLEM_PUBLISHER,
  RCLEM_SUBSCRIPTION,
  RCLEM_SERVICE,
  RCLEM_CLIENT,
  RCLEM_TIMER,
  RCLEM_EVENT,
  RCLEM_GUARD,
} rclem_kind;

/* The QoS events a slot can watch, mirrored by event_code in rcl.emel. The first three belong to a
 * publisher, the others to a subscription. */
typedef enum rclem_event_kind {
  RCLEM_EV_OFFERED_DEADLINE = 0,
  RCLEM_EV_LIVELINESS_LOST,
  RCLEM_EV_OFFERED_INCOMPATIBLE,
  RCLEM_EV_REQUESTED_DEADLINE,
  RCLEM_EV_LIVELINESS_CHANGED,
  RCLEM_EV_REQUESTED_INCOMPATIBLE,
  RCLEM_EV_MESSAGE_LOST,
  RCLEM_EV_KINDS
} rclem_event_kind;

/* What wakes a slot's waiter. */
typedef enum rclem_readiness {
  RCLEM_BY_NOTHING = 0, /* publishers, nodes, guards */
  RCLEM_BY_RMW,         /* rmw on-new-data callback (Events) */
  RCLEM_BY_WAIT_SET,    /* the wait thread (WaitSet, or Events fallback) */
  RCLEM_BY_TIMERFD,     /* the slot's timerfd, watched by the runtime (Events timers) */
} rclem_readiness;

#define RCLEM_KEEPALIVE_MS (INT64_C(1) << 40)
#define RCLEM_BURST 32 /* takes in a row before a suspending take yields once (yield, above) */
#define RCLEM_SERVER_POLL_MS 50
#define RCLEM_EVENT_POLL_MS 100 /* WaitSet: see "qos event" */
#define RCLEM_CHUNK 256
#define RCLEM_MAX_CHUNKS 4096
#define RCLEM_MAX_FILTER_PARAMS 100 /* rcl_subscription_options_set_content_filter_options */

typedef struct rclem_waiter {
  _Atomic(em_task *) task;
  atomic_int pending;
  atomic_int cancelled; /* set by cancel_cb: the waiting task was interrupted */
  /* Runtime thread only: the task being armed, and whether em_on_cancel fired on the spot. */
  em_task *arming;
  bool arming_cancelled;
} rclem_waiter;

/* One pending client call. Owned by the client slot, under calls_lock. */
typedef struct rclem_call {
  int64_t seq;
  rclem_waiter waiter;
  uint8_t *response; /* malloc'd CDR once it arrived */
  size_t response_len;
  bool arrived;
  bool failed;  /* arrived, but could not be serialized: its take reports the error */
  struct rclem_call *next;
} rclem_call;

/* Type support for a service or client: the service handle, and per side the message handle (for
 * rmw_serialize) and the introspection members (to allocate the C struct rcl_take_* fills). */
typedef struct rclem_srv_types {
  const rosidl_service_type_support_t *service;
  const rosidl_message_type_support_t *request, *response;
  const rosidl_typesupport_introspection_c__MessageMembers *request_members, *response_members;
} rclem_srv_types;

typedef struct rclem_ctx rclem_ctx;

typedef struct rclem_slot {
  uint32_t index;
  atomic_uint generation; /* 1..2^31-1, bumped on free */
  atomic_int kind;        /* rclem_kind; RCLEM_FREE when not in use */
  uint32_t next_free;     /* index + 1 of the next free slot, under table.lock */
  rclem_ctx *ctx;
  struct rclem_slot *node; /* the owning node, for entities */
  rclem_readiness readiness;
  atomic_int closed; /* closing or context shut down: parks complete with SHUTDOWN */
  atomic_int cb_busy; /* rmw callbacks running now; never reset (a stale one may still count) */

  rclem_waiter wake;        /* subscription, service, timer, event: the one waiter */
  rclem_waiter server_wake; /* client: wait_for_service */

  /* Wait-set membership, under ctx->ws_lock. */
  bool watched; /* a task is parked: include in the next rcl_wait */
  bool ws_member;
  struct rclem_slot *ws_next;

  /* Client calls; an event's stash. */
  pthread_mutex_t calls_lock;
  rclem_call *calls;

  union {
    rcl_node_t node;
    rcl_publisher_t publisher;
    rcl_subscription_t subscription;
    rcl_service_t service;
    rcl_client_t client;
    rcl_timer_t timer;
    rcl_event_t event;
  } rcl;
  const rosidl_message_type_support_t *msg_types; /* publisher, subscription */
  rclem_srv_types srv_types;                      /* service, client */
  rcl_timer_call_info_t timer_info;               /* last fire, runtime thread only */
  int timer_fd;                                   /* Events timers; -1 otherwise */
  uint32_t burst;                                 /* takes in a row, runtime thread only */
  atomic_int triggered; /* guards: set by trigger, cleared by take_trigger */
  int64_t taken_at; /* received_timestamp of the last message taken, ns; runtime thread only */
  bool yield;                                     /* the next park yields, runtime thread only */
  struct rclem_slot *parent;            /* event: its publisher or subscription */
  int32_t event_kind;                   /* event: rclem_event_kind */
  int64_t events[RCLEM_EV_KINDS];       /* publisher, subscription: each live event slot, 0 if none */
  /* publisher, subscription: per kind, the totals last reported (as take_totals gives them), runtime
   * thread only */
  int64_t events_seen[RCLEM_EV_KINDS][2];
  int64_t event_fields[5];              /* event: the last TAKEN status, runtime thread only */
  int64_t event_stash[2]; /* event, wait set: the totals the wait thread last took, under calls_lock */
  bool event_stashed;     /* event, wait set: event_stash holds a take */
  bool event_kept;        /* event: its watcher closed, the wait thread still drains it */
} rclem_slot;

struct rclem_ctx {
  rcl_context_t rcl;
  rcl_init_options_t init_options;
  rclem_executor executor;
  int argc;
  char **argv;
  bool started;
  atomic_int shutdown;
  rclem_waiter shutdown_wake;
  rcl_clock_t steady_clock;

  /* The wait thread: started for WaitSet, or on the first RCL_RET_UNSUPPORTED under Events. */
  pthread_mutex_t ws_lock;
  pthread_cond_t ws_cond;
  pthread_t ws_thread;
  bool ws_running;
  bool ws_in_wait; /* the wait thread is inside rcl_wait with a snapshot of members */
  uint64_t ws_epoch; /* bumped each time the wait thread leaves rcl_wait */
  atomic_int ws_failed; /* rcl_wait failed and the wait thread stopped; ws_error says why */
  rcl_guard_condition_t ws_wake;
  rcl_wait_set_t ws;
  rclem_slot *ws_members; /* slots served by the wait thread */
  char ws_error[512];

  struct rclem_ctx *next_live; /* signal relay list */
};

/* ---- Externals (prototypes fixed by the table of spec 12.4; see rcl.emel) ---- */

void *rclem_context_new(int32_t executor);
void rclem_context_arg(void *ctx, const char *arg);
bool rclem_context_start(void *ctx);
void rclem_context_free(void *ctx);
void rclem_context_close(void *ctx);
void rclem_context_shutdown(void *ctx);
bool rclem_context_is_shutdown(void *ctx);
void rclem_context_park(void *ctx, em_task *task);

int64_t rclem_node_open(void *ctx, const char *name, const char *namespace_);
void rclem_node_close(int64_t node);
char *rclem_node_logger_name(int64_t node);

void rclem_log(const char *logger, int32_t severity, const char *message);
void rclem_log_set_level(const char *logger, int32_t level);
char *rclem_node_name(int64_t node);
char *rclem_node_namespace(int64_t node);
char *rclem_node_resolve_name(int64_t node, const char *name, bool is_service);
em_bytes rclem_node_params(int64_t node);

int64_t rclem_publisher_open(int64_t node, const char *topic, const char *type_name, int32_t history,
                             int32_t depth, int32_t reliability, int32_t durability,
                             int64_t deadline_ms, int64_t lifespan_ms, int32_t liveliness,
                             int64_t lease_ms);
int64_t rclem_subscription_open(int64_t node, const char *topic, const char *type_name,
                                int32_t history, int32_t depth, int32_t reliability,
                                int32_t durability, int64_t deadline_ms, int64_t lifespan_ms,
                                int32_t liveliness, int64_t lease_ms);
int64_t rclem_filtered_subscription_open(int64_t node, const char *topic, const char *type_name,
                                         int32_t history, int32_t depth, int32_t reliability,
                                         int32_t durability, int64_t deadline_ms,
                                         int64_t lifespan_ms, int32_t liveliness, int64_t lease_ms,
                                         const char *expression, const uint8_t *params,
                                         size_t params_len);
int64_t rclem_service_open(int64_t node, const char *name, const char *type_name, int32_t history,
                           int32_t depth, int32_t reliability, int32_t durability,
                           int64_t deadline_ms, int64_t lifespan_ms, int32_t liveliness,
                           int64_t lease_ms);
int64_t rclem_client_open(int64_t node, const char *name, const char *type_name, int32_t history,
                          int32_t depth, int32_t reliability, int32_t durability,
                          int64_t deadline_ms, int64_t lifespan_ms, int32_t liveliness,
                          int64_t lease_ms);
int64_t rclem_timer_open(int64_t node, int64_t period_ms);
int64_t rclem_event_open(int64_t parent, int32_t kind);
int64_t rclem_guard_open(int64_t node);
void rclem_slot_close(int64_t slot);

int32_t rclem_slot_publish(int64_t slot, const uint8_t *data, size_t len);
em_bytes rclem_slot_take(int64_t slot, bool capped);
em_bytes rclem_slot_take_request(int64_t slot);
int32_t rclem_slot_send_response(int64_t slot, const uint8_t *header, size_t header_len,
                                 const uint8_t *data, size_t len);
int64_t rclem_slot_send_request(int64_t slot, const uint8_t *data, size_t len);
em_bytes rclem_slot_take_response(int64_t slot, int64_t seq);
int32_t rclem_slot_timer_fire(int64_t slot);
int64_t rclem_slot_timer_expected(int64_t slot);
int64_t rclem_slot_timer_actual(int64_t slot);
void rclem_slot_timer_cancel(int64_t slot);
void rclem_slot_timer_reset(int64_t slot);
bool rclem_slot_server_ready(int64_t slot);
int32_t rclem_slot_trigger(int64_t slot);
int32_t rclem_slot_take_trigger(int64_t slot);
int32_t rclem_slot_matched(int64_t slot);
int64_t rclem_slot_taken_at(int64_t slot);
int32_t rclem_slot_take_event(int64_t slot);
int32_t rclem_slot_event_kind(int64_t slot);
int64_t rclem_slot_event_field(int64_t slot, int32_t index);
int32_t rclem_slot_assert_liveliness(int64_t slot);
bool rclem_slot_filtered(int64_t slot);
void rclem_slot_park(int64_t slot, int64_t key, em_task *task);
void rclem_slot_park_server(int64_t slot, em_task *task);

int32_t rclem_last_status(void);
char *rclem_last_error(void);

#endif
