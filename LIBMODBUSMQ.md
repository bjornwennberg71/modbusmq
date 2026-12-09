# libmodbusmq

The Modbus TCP/RTU library underneath `modbusmq`. Single-threaded, event-driven,
and free of any I/O of its own: it never blocks, never spawns a thread, and never
calls `poll()` behind your back. You own the loop. The library tells you which
descriptor to watch, what to watch it for, and how long to sleep — you call
`poll()` (or `select()`, or whatever your framework already runs) and hand the
result back.

That is the whole design. It exists so a gateway can talk to several devices over
several adapters, on one thread, in a program that is also doing other things.

`modbusmq.h`, `modbusmq_time.h`, `modbusmq_config.h` and `modbusmq_log.h` are
the headers installed, and a `modbusmq_context_t *` is opaque, so the internals
can move without breaking you.

TCP and RTU go through the same state machine. Framing, CRC and header parsing
live behind a vtable chosen when you create the context, so with the exception of
two RTU-only tuning calls, every function below behaves identically on both.

**[MODBUSMQ.md](MODBUSMQ.md)** is the guide to the `modbusmq` program.
**[config/CONFIG.md](config/CONFIG.md)** is the config key reference.

---

## 1. Build and link

```bash
bash setup.sh
(cd release && make && make install)
```

That leaves `libmodbusmq.so.<version>` with the usual `libmodbusmq.so` and
`libmodbusmq.so.<major>` symlinks, the static `libmodbusmq.a`, and the public
headers in `include/modbusmq/`. The include path points into that directory, so
you write `#include "modbusmq.h"`, not `<modbusmq/modbusmq.h>`.

From CMake:

```cmake
find_package(modbusmq CONFIG REQUIRED)
target_link_libraries(myprog modbusmq::modbusmq)          # shared
target_link_libraries(myprog modbusmq::modbusmq_static)   # or static
```

Or with pkg-config:

```bash
cc myprog.c $(pkg-config --cflags --libs modbusmq) -o myprog
```

`SOVERSION` is the major version, so you link against `libmodbusmq.so.2` and a
minor or build bump does not force a relink.

```c
#include "modbusmq.h"
```

Everything is `extern "C"`-guarded, so C++ callers need nothing extra.

---

## 2. A context, and a connection

A context is one connection to one bus. Build it from a connect string, or from
the RTU line parameters directly:

```c
struct modbusmq_context_t *context = modbusmq_tcp_context("tcp://192.168.1.50:502");

// or
struct modbusmq_context_t *context =
    modbusmq_rtu_context("/dev/ttyUSB0", 9600, 'N', 8, 1);   // device, baud, parity, databits, stopbit
```

If you are taking the connect string from a config file or a command line, let
the library parse it and pick the transport for you:

```c
modbusmq_connect_t connect;

if (modbusmq_parse_connect_string(argv[1], &connect) != 0)
{
    fprintf(stderr, "bad connect string\n");
    return -1;
}

struct modbusmq_context_t *context =
    (connect.connect_type == MODBUSMQ_CONNECT_TCP)
        ? modbusmq_tcp_context(argv[1])
        : modbusmq_rtu_context(connect.device, connect.baudrate, connect.parity,
                               connect.databits, connect.stopbit);
```

Note the RTU field order in the string is `baud:stopbit:databits:parity` — parity
last, and the first three are read numerically, so putting parity earlier fails
the parse. The argument order of `modbusmq_rtu_context()` is *not* the same as
the string's: parity is the third argument. Take the fields off
`modbusmq_connect_t` rather than counting positions by hand.

Then connect, and say which slave you are addressing:

```c
if (modbusmq_connect(context) != 0)
{
    fprintf(stderr, "unable to connect\n");
    return -1;
}

modbusmq_set_slave(context, 39);
```

`modbusmq_set_slave()` applies to frames you build *after* it. On a shared RTU
bus with several slaves, set it again before building each device's request.

`modbusmq_free()` releases the context; `modbusmq_close()` drops the connection
but keeps the context, which is what you want in a reconnect loop.

---

## 3. The smallest useful program

One request, wait for the answer, print it. `modbusmq_send()` is the blocking
convenience path — it runs the same state machine internally until the
transaction completes or your timeout expires.

```c
modbusmq_msg_t msg;
memset(&msg, 0, sizeof(msg));

modbusmq_frame_read_input_registers(context, &msg.frame[0], 0x0000, 4);

int rc = modbusmq_send(context, &msg, 2000);   // wait up to 2000 ms
```

`modbusmq_send()` returns **0** for a complete, validated response, **> 0** when
the wait expired without one, and **< 0** on error. A timeout is not an error
here — it is an ordinary outcome on a bus where a device is slow or absent, so
check for it explicitly rather than testing `rc != 0`.

```c
if (rc > 0)
{
    fprintf(stderr, "no response within 2000 ms\n");
}
else if (rc < 0)
{
    fprintf(stderr, "send failed: %s\n", modbusmq_strerror(rc));
}
else
{
    uint8_t *data   = modbusmq_frame_data(context,   &msg.frame[1]);
    int      nbytes = modbusmq_frame_nbytes(context, &msg.frame[1]);

    for(int i = 0; i + 1 < nbytes; i += 2)
    {
        printf("%d\n", modbusmq_read_int16_ab(data + i));
    }
}
```

**`frame[0]` is the request, `frame[1]` is the response.** Zero the message,
build into `frame[0]`, read out of `frame[1]`. The builder marks the frame as the
writer for you, so you do not set `is_writer` yourself.

`modbusmq_send()` is fine for a one-shot tool. For anything that has to stay
responsive while it waits, use the loop instead — that is section 5.

---

## 4. Building requests

Each builder writes one request into a frame and returns the frame length, or
`< 0` on error. `addr` is the Modbus address; `naddr` counts registers, `nbits`
counts coils.

```c
// reads
modbusmq_frame_read_input_registers(context,   &msg.frame[0], addr, naddr);  // fn 04
modbusmq_frame_read_holding_registers(context, &msg.frame[0], addr, naddr);  // fn 03
modbusmq_frame_read_coil_bits(context,         &msg.frame[0], addr, nbits);  // fn 01
modbusmq_frame_read_input_bits(context,        &msg.frame[0], addr, nbits);  // fn 02

// writes
modbusmq_frame_write_register(context,       &msg.frame[0], addr, value);            // fn 06
modbusmq_frame_write_registers(context,      &msg.frame[0], addr, naddr, values);    // fn 16
modbusmq_frame_write_coil_bit(context,       &msg.frame[0], addr, on);               // fn 05
modbusmq_frame_write_coil_bits(context,      &msg.frame[0], addr, nbits, bits);      // fn 15
modbusmq_frame_write_mask_registers(context, &msg.frame[0], addr, and_mask, or_mask);// fn 22
```

Two details worth knowing before you hit them:

- `modbusmq_frame_write_coil_bit()` takes `value` as a boolean and encodes the
  protocol's `0xFF00` / `0x0000` itself. Pass 1, not 0xFF00.
- `modbusmq_frame_write_coil_bits()` takes **one byte per coil**, non-zero
  meaning on — not packed bits. `nbits` may be 1..1968. The library packs them.

For reads of bit types, the device answers with the coils packed eight to a byte;
`naddr`/`nbits` is a coil count, not a byte count.

---

## 5. The event loop

This is the part that matters, and the reason the library exists.

Two calls drive it. `modbusmq_loop_prepare()` tells you what to wait for:
it returns the file descriptor (or `< 0` if the connection is gone), fills in how
long you may sleep, and sets the poll events the library currently wants.
It overwrites `events` rather than ORing into it (since 2.6.0), so add any bits
of your own after the call.
`modbusmq_loop_write_read()` takes the `revents` you got back and advances the
state machine — writing the pending request, or reading the response, as the
descriptor allows.

```c
while(1)
{
    struct pollfd pollfds[4];
    millitime_t   millisleep = 1000;      // your own default ceiling
    int           nfds = 0;

    memset(pollfds, 0, sizeof(pollfds));

    int fd = modbusmq_loop_prepare(context, &millisleep, &pollfds[nfds].events);
    if (fd < 0)
    {
        // connection is gone — reconnect, see section 7
        break;
    }

    pollfds[nfds].fd      = fd;
    pollfds[nfds].events |= POLLERR | POLLHUP;
    nfds++;

    // ... add your own descriptors here; they are just more entries ...

    if (poll(pollfds, nfds, millisleep) < 0)
    {
        break;
    }

    if (pollfds[0].revents & (POLLIN | POLLOUT | POLLERR | POLLHUP))
    {
        int rc = modbusmq_loop_write_read(context, pollfds[0].revents);
        // see section 7 for what rc means
    }
}
```

`millisleep` is the point of the whole arrangement: it comes back as the time
until the next subscription is due, so an idle poller sleeps exactly as long as
it should and no longer. Lower it afterwards if one of your own timers is due
sooner — never raise it.

It is a genuine **in/out** parameter: what you pass in is your own ceiling, and
the library only ever lowers it to whenever the next subscription is due. Pass 0
to say you have no ceiling of your own and take the 1000 ms default. So a caller
with its own timer due in 250 ms passes 250 and gets 250 back unless a
subscription beats it.

Nothing here is exclusive. Your MQTT socket, your control socket, your timer
descriptor all go into the same `pollfds` array. The library asks only that it
gets its descriptor watched and its `revents` handed back.

---

## 6. Subscriptions and callbacks

A subscription is a request repeated on an interval. Register the message once
and the library re-issues it forever, calling you back with each response.

Subscriptions need a config on the context first — `modbusmq_subscribe()` refuses
without one, because the subscription callback hands you back the
`modbusmq_input_t` that produced the response:

```c
modbusmq_set_config(context, modbusmq_config_get());
```

Then register the callbacks and the subscriptions:

```c
void on_subscription(struct modbusmq_context_t *context,
                     modbusmq_msg_t *msg,
                     struct modbusmq_input_t *input)
{
    uint8_t *data   = modbusmq_frame_data(context,   &msg->frame[1]);
    int      nbytes = modbusmq_frame_nbytes(context, &msg->frame[1]);
    // decode and do something with it
}

modbusmq_set_subscription_callback(context, on_subscription);

modbusmq_msg_t msg;
memset(&msg, 0, sizeof(msg));

modbusmq_set_slave(context, 39);
modbusmq_frame_read_input_registers(context, &msg.frame[0], 0x000F, 7);

modbusmq_subscribe(context, &msg, 2000);   // every 2000 ms
```

**The message is copied.** Both `modbusmq_subscribe()` and `modbusmq_post()`
`memcpy` it into their own queue entry, so a stack `modbusmq_msg_t` reused in a
loop is fine — build, register, `memset`, build the next one.

Three callbacks are available:

| callback | fires on |
| --- | --- |
| `modbusmq_set_message_callback()` | a one-shot posted with `modbusmq_post()` completing |
| `modbusmq_set_subscription_callback()` | a subscription's response arriving |
| `modbusmq_set_error_callback()` | a request being given up on |

`modbusmq_post()` queues a one-shot alongside the subscriptions — that is how a
command arriving from elsewhere becomes a write on the bus without disturbing the
polling. It is fire-and-forget: it returns once the message is queued, not once
it has been sent.

Every message carries a `req_id`, stamped by the library and never reused, so a
subscription polling the same slave every two seconds gets a fresh one per poll.
On RTU there is no transaction id on the wire, so this is a local correlation id
— it is what lets you tie an error on a shared bus back to the device that caused
it. `modbusmq_msg_tag()` formats the `[req 4711 slave 3 addr 0x01F4]` prefix that
every error line in the library carries. It returns a pointer to a static buffer:
fine in a single-threaded library, but never use it twice in one `printf`.

### Round mode and the focus slave

With `input.query_mode = rounds` in the config (see "Round mode" in
[config/CONFIG.md](config/CONFIG.md)) the same `modbusmq_subscribe()` calls
build a round list instead of timers, and the interval argument is ignored.
Each subscription takes its tier from the config input it reads. Callbacks fire
exactly as in the other modes, and a failed request goes to the error callback
and does not hold the round up.

```c
// also read slave 7's deep inputs in every round, e.g. while a UI shows it
modbusmq_set_focus(context, 7);    // 0, or < 0: not rounds mode, or slave 7 has no deep input
modbusmq_get_focus(context);       // 7; -1 when none
modbusmq_set_focus(context, -1);   // back to round-robin only

uint32_t rounds;
int      last_ms;
modbusmq_round_stats(context, &rounds, &last_ms);  // rounds started, duration of the last one

millitime_t start;
modbusmq_round_start(context, &start);            // millitime() when the current round started
```

A focus change takes effect from the next round; the round already queued
keeps the focus it started with.

With module templates in the config (`module.count`, `slave = module`), a UI
knows a module by the id its topics carry: the `module.id` entry, or the index
0..`module.count`-1. Map that id to the slave with the one helper rather than
doing the lookup in the application:

```c
int slave = modbusmq_module_slave(context, 6);  // slave of the module publishing as 6; < 0 when none
modbusmq_set_focus(context, slave);
```

---

## 7. Errors, and which ones are fatal

`modbusmq_loop_write_read()` returns 0, or one of three codes. **Telling them
apart is the single most important thing to get right in a long-running
program**, because the obvious reflex — tear down the connection on any error —
is wrong for two of the three.

```c
int rc = modbusmq_loop_write_read(context, pollfds[0].revents);

if (rc == MODBUSMQ_ERR_PROTOCOL)
{
    // A frame was rejected: bad slave id, function, byte count or CRC. The
    // library has already discarded it and resynced the stream. The connection
    // is FINE. Log it and keep going — the next queued request starts from a
    // clean stream. Reconnecting here would throw away every other
    // subscription's progress over one bad frame.
    log_it(rc);
}
else if (rc < 0)
{
    // MODBUSMQ_ERR_TRANSPORT: the connection itself is gone.
    modbusmq_close(context);
    modbusmq_reset_queue(context);
    reconnect_later();
}
```

`MODBUSMQ_ERR_TIMEOUT` never comes back from the loop functions at all. A request
that went out and got nothing back within the frame timeout is simply dropped and
the queue moves on; you hear about it through the error callback only.

`MODBUSMQ_ERR_EXCEPTION` is the same kind of code: error callback only. It means
the device answered, in time and in good order, to say no — the reply carries the
function code with the exception bit set and an exception code giving the reason.
The loop functions report it as `MODBUSMQ_ERR_PROTOCOL`, because what a caller
has to do about the stream is identical either way and the distinction is about
the request, not the connection. So an existing `if (rc == MODBUSMQ_ERR_PROTOCOL)`
keeps working unchanged; what changes is that the error callback can now tell a
refusal apart from a corrupt frame:

```c
void on_error(struct modbusmq_context_t *context, modbusmq_msg_t *msg, int error)
{
    if (error == MODBUSMQ_ERR_EXCEPTION)
    {
        int code = modbusmq_frame_exception_code(context, &msg->frame[1]);

        fprintf(stderr, "%s device refused it: %s (%d)\n",
                modbusmq_msg_tag(context, msg), modbusmq_exception_string(code), code);
        return;
    }

    fprintf(stderr, "%s %s\n", modbusmq_msg_tag(context, msg), modbusmq_strerror(error));
}
```

An exception reply also ends the request there and then. It used to be stepped
over as if it were a late frame for somebody else, leaving the request to die of
the frame timeout seconds later and report the wrong reason for it.

`modbusmq_reset_queue()` on a lost connection matters: it clears requests that
were mid-flight so the reconnected stream does not start by trying to finish a
transaction the device never heard.

The error callback gives you the failed pair and the code:

```c
void on_error(struct modbusmq_context_t *context, modbusmq_msg_t *msg, int error)
{
    fprintf(stderr, "%s %s\n", modbusmq_msg_tag(context, msg), modbusmq_strerror(error));
}
```

`msg` is owned by the library and is freed as soon as the callback returns. Copy
anything that must outlive it.

`modbusmq_strerror()` takes either a `MODBUSMQ_ERR_*` code or an `errno` and
describes it — the library's codes are negative and an `errno` is not, so the
sign picks the namespace and one call covers both. Modbus exception codes
reported by a device are a third namespace (small positive numbers that would
collide with `errno`) and are not handled there; read those with
`modbusmq_frame_exception_code()`, which returns the code only when the frame
really is a complete exception reply and 0 otherwise, and name them with
`modbusmq_exception_string()`. (`modbusmq_frame_error_code()` still exists and
reads the byte at the code's offset whatever is there, which is only safe once
you already know the frame is an exception.)

### Logging

The library logs through `modbusmq_logf()`: timestamped, errors to stderr, the
rest to stdout. To route those lines into your own logger instead:

```c
#include "modbusmq_log.h"

static void
log_handler(int level, const char *message, void *user)
{
    // level is MODBUSMQ_LOG_ERROR, MODBUSMQ_LOG_INFO or MODBUSMQ_LOG_DEBUG.
    // message has no timestamp, no level tag and no trailing newline.
}

modbusmq_log_set_handler(log_handler, NULL);   // NULL restores the default
```

The handler is process-wide, and messages are cut at 1023 bytes. Don't parse
the text to detect failures: the return codes and `error_cb` above carry them.

---

## 8. Decoding values

The raw readers take a pointer into the response payload:

```c
int   modbusmq_read_int16_ab(const uint8_t *data);        // unsigned, big endian
int   modbusmq_read_int16_ba(const uint8_t *data);        // unsigned, byte swapped
int   modbusmq_read_int16_ab_signed(const uint8_t *data); // two's complement
int   modbusmq_read_int16_ba_signed(const uint8_t *data);
int   modbusmq_read_int32_abcd(const uint8_t *data);
int   modbusmq_read_int32_badc(const uint8_t *data);
float modbusmq_read_float_abcd(const uint8_t *data);
float modbusmq_read_float_badc(const uint8_t *data);
float modbusmq_read_float_dcba(const uint8_t *data);
```

The plain `_ab` / `_ba` pair is **unsigned** — a negative reading comes back as a
large positive number. Use the `_signed` variants for anything that can go below
zero, such as a current or a temperature.

If you are driving the library from a config, `modbusmq_read_channel()` does the
whole job for a channel — byte order, then `add`, then `mod`, then `mul` — and
`modbusmq_channel_in_range()` tells you first whether the channel actually lies
inside the data that came back. `modbusmq_channel_format_value()` turns the
result into the text to print or publish, and `modbusmq_channel_publish_decide()`
applies the channel's publish policy. Those four are what the `modbusmq` program
is built out of; a program with its own idea of what to do with a value can
ignore them and read the bytes directly.

`modbusmq_write_encode_block()` does the same for a whole block: it takes one
value per `write.N.channel.M`, scales each by that channel's own `add`/`mod`/`mul`
and lays the results out as the registers of one function 16 frame. Pass a
negative count to use the channels' configured defaults instead of a value list.
Every register of the block is written — the config validator has already refused
a block with a gap in it, so there is no partially specified block to reason
about and no read-modify-write to make atomic.

On the way out, `modbusmq_write_encode()` is the exact inverse of
`modbusmq_read_channel()`: it undoes a write entry's `add`/`mod`/`mul` and
encodes the result into up to two registers in wire order, rejecting values that
do not fit the format rather than truncating them.

### Text channels

A serial number, a firmware version and a timestamp cannot go through any of
the above, because `modbusmq_read_channel()` returns a `float` and a `float`
has 24 bits of mantissa. An eight-digit serial number exceeds 2^24 and loses
its low digits; an epoch-seconds timestamp is around 2^31 and quantises to
steps of about two minutes. So those formats have a reader of their own:

```c
int modbusmq_format_is_text(int format);
int modbusmq_read_channel_text(modbusmq_context_t *context, modbusmq_msg_t *msg,
                               const modbusmq_input_t *input, const modbusmq_channel_t *channel,
                               char *buf, size_t len);   // chars written, < 0 on error
```

Branch once on the predicate and the rest of the path is unchanged:

```c
char value[MODBUSMQ_TEXT_MAX];
float f = 0;

if (modbusmq_format_is_text(channel->format))
{
    if (modbusmq_read_channel_text(context, msg, input, channel, value, sizeof(value)) < 0)
    {
        continue;  // skipped, not published: a wrong serial number looks like a right one
    }
}
else
{
    f = modbusmq_read_channel(context, msg, input, channel);
    modbusmq_channel_format_value(input, channel, f, value, sizeof(value));
}

char topic[256];

if (modbusmq_channel_topic(input, channel, topic, sizeof(topic)) == 0 &&
    modbusmq_channel_publish_decide(input, channel, f, value, millitime()) == 1)
{
    publish(topic, value);
}
```

Read the topic through `modbusmq_channel_topic()`, never `channel->topic`: the
module copies of a template input share one channel array (2.7.0), so its
topics still hold `%i`. The publish state lives per input in `input->state`.

`modbusmq_channel_publish_decide()` already judges "unchanged" on the printed
text, so `on_change`, `min_interval` and `max_interval` work on a serial number
exactly as they do on a voltage. `min_change` and `min_change_rel` are
magnitude gates and do not apply; the config parser rejects them on a text
channel, and the runtime skips them regardless.

`modbusmq_format_is_time()` and `modbusmq_format_is_epoch()` narrow the set
further: the first is what `channel.timefmt` applies to, the second is the
subset carrying a real instant and therefore the only one `channel.timezone`
can convert. `modbusmq_encode_text()` is the inverse, and exists so
`modbusmq_server` can serve a textual default the way a real device would.

See `config/CONFIG.md` for the format names and what each one decodes to.

---

## 9. RTU tuning

Two knobs, both RTU-only and both harmless to call on TCP:

```c
modbusmq_rtu_rts_delay(context, 10000);    // microseconds to wait before writing
modbusmq_frame_timeout(context, 1000);     // ms to wait for a frame before giving up
```

`modbusmq_rtu_rts_delay()` is the one to reach for when an RS-485 adapter drops
or mangles frames: it delays the write long enough for the line to settle after
the driver is enabled. The defaults are 10 ms and 1000 ms.

---

## 10. Rules and limits

- **Single-threaded.** One context belongs to one thread, and the library assumes
  it. There is no locking anywhere. Several contexts on several buses in one
  thread is the intended shape; one context shared between threads is not.
- **No I/O of its own.** It never calls `poll()` or sleeps on your behalf — with
  the deliberate exception of `modbusmq_send()`, which is documented as blocking.
- **Messages are copied on queue.** `modbusmq_post()` and `modbusmq_subscribe()`
  take their own copy; a stack `modbusmq_msg_t` is fine.
- **Callback messages are not.** A `modbusmq_msg_t *` handed to a callback dies
  when the callback returns.
- **`modbusmq_msg_tag()` returns a static buffer.** Never twice in one `printf`.
- **Frames cap at `MODBUSMQ_FRAME_MAX` (260 bytes)**, the Modbus maximum.
- **`modbusmq_set_slave()` affects frames built after it**, not the context
  globally in any retroactive sense.
- **Only `modbusmq.h`, `modbusmq_time.h`, `modbusmq_config.h` and
  `modbusmq_log.h` are installed.** `modbusmq_internal.h`,
  `modbusmq_rtu.h` and `modbusmq_tcp.h` are not part of the API, and the context
  struct is opaque on purpose.

---

## See also

- **[MODBUSMQ.md](MODBUSMQ.md)** — the `modbusmq` program, if a config file will
  do the job instead of C.
- **[config/CONFIG.md](config/CONFIG.md)** — every config key.
- `programs/modbusmq_query.c` — the smallest real consumer, one blocking request.
- `programs/modbusmq.c` — the full event loop, subscriptions, reconnect handling
  and a second (MQTT) descriptor sharing the same `poll()`.
