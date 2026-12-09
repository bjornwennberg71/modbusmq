//////////////////////////////////////////////////////////////////////////////
// 
// bjornwennberg71@gmail.com
// 
// modbusmq.c
//

// INCLUDES ////////////////////////////////////////////////////////////////
#include "modbusmq_internal.h"
#include "modbusmq_tcp.h"
#include "modbusmq_rtu.h"
#include "modbusmq_log.h"
#include "modbusmq_config.h"

#include <stdlib.h>
#include <assert.h>
#include <math.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <time.h>

#include <sys/ioctl.h>
#include <netdb.h>
#include <poll.h>

static int modbusmq_debug = 0;

static int  modbusmq_flush(modbusmq_context_t *context);
static void modbusmq_resync(modbusmq_context_t *context);

/**
 * 
 * @brief set the debug level
 * 
 * @param nlevel: 0=off, > 0 increases verbosity level. level=1 and level=2 is in use
 */
void
modbusmq_set_debug(int nlevel)
{
    modbusmq_debug = nlevel;
}

/**
 * 
 * 
 * @brief returns the debug level
 * @return debug-level
 */
int
modbusmq_get_debug()
{
    return modbusmq_debug;
}

/**
 * @brief sets context->config to config
 * 
 * @param context: allocated context
 *  @param config: modbusmq config
 *
 */ 
int
modbusmq_set_config(struct modbusmq_context_t *context, struct modbusmq_config_t *config)
{
    if (!context)
    {
        errno = EINVAL;
        return -1;
    }

    context->config = config;
    return 0;
}


/**
 * 
 * @brief set the slave id
 * 
 * @param context: allocated context
 * @param slave_id: slave id to communicate with device
 *
 * @return 0 on success
 */
int
modbusmq_set_slave(modbusmq_context_t *context, int slave_id)
{
    if (!context)
    {
        errno = EINVAL;
        return -1;
    }

    context->slave_id = slave_id;
    return 0;
}

/**
 * 
 * @brief get the slave id
 * 
 * @param context: allocated context
 * @return slave_id or < 0 on error
 */
int
modbusmq_get_slave(modbusmq_context_t *context)
{
    if (!context)
    {
        errno = EINVAL;
        return -1;
    }

    return context->slave_id;
}


/**
 * 
 * @brief sets the frame_timeout in milliseconds
 * If a frame uses longer time to send/receive as specified here, then the library gives up
 * sending/receiving and returns an error in whichever function you were using
 * 
 * @param context: allocated context
 * @param timeout_ms: milliseconds to wait for a complete send/receive
 *
 * @return 0 on success or < 0 on error
 */
int
modbusmq_frame_timeout(struct modbusmq_context_t *context, int timeout_ms)
{

    if (!context || timeout_ms < 0)
    {
        errno = EINVAL;
        return -1;
    }
    
    context->frame_timeout_ms = timeout_ms;
    
    return 0;
}


/**
 * 
 * @brief frees up allocated resources
 * 
 * @param context: allocated context to free
 */
void
modbusmq_free(modbusmq_context_t *context)
{
    if (!context)
    {
        return;
    }

    if (context->config)
    {
        modbusmq_config_close();
        context->config = NULL;
    }

    free(context->raw_text);
    context->raw_text = NULL;
    context->raw_cb   = NULL;

    context->cb.modbusmq_free(context);
    
    if (context->fd >= 0)
    {
        close(context->fd);
        context->fd = -1;
    }

    {
        modbusmq_msg_wrapper_t *elem = context->msg_wrapper_head;
        while(elem)
        {
            modbusmq_msg_wrapper_t *next = elem->next;
            free(elem);
            elem = next;
        }
    }

    {
        modbusmq_timer_t
            *elem = context->timer_head,
            *next = NULL;
        while(elem)
        {
            if (!next)
            {
                next = elem->next;
            }
            free(elem);
            elem = next;
            if (next)
            {
                next = next->next;
            }
        }
    }
    
    free(context);
}

/**
 * 
 * @brief sets the callback to be executed when a message is received from the device
 *
 * For normal messages only.

 * @param context: allocated context
 * @param pointer to void function to be called
 */
void
modbusmq_set_message_callback(modbusmq_context_t *context,  void (*message_cb)(modbusmq_context_t *context, modbusmq_msg_t *msg))
{
    if (!context)
    {
        errno = EINVAL;
        return;
    }

    context->message_cb = message_cb;
}

/**
 * 
 * @brief sets the subscribe callback function to be called when a frame has been received from the device
 *
 * For subscription messages only
 * 
 * @param context: allocated context
 * @param void function that will be executed when a frame has been received
 */
void
modbusmq_set_subscription_callback(modbusmq_context_t *context,  void (*subscribe_cb)(modbusmq_context_t *context, modbusmq_msg_t *msg, modbusmq_input_t *input))
{
    if (!context)
    {
        errno = EINVAL;
        return;
    }

    context->subscribe_cb = subscribe_cb;
}

/**
 *
 * @brief sets the callback to be called when a request is given up on
 *
 * The log lines name the failing device, but a caller that has to act on it —
 * mark a slave offline, back off, raise an alarm — should not have to parse
 * them. This hands over the failed message itself, so slave id, address and
 * req_id are readable directly.
 *
 * @param context: allocated context
 * @param error_cb: function called with the failed message and a MODBUSMQ_ERR_* code
 */
void
modbusmq_set_error_callback(modbusmq_context_t *context, void (*error_cb)(modbusmq_context_t *context, modbusmq_msg_t *msg, int error))
{
    if (!context)
    {
        errno = EINVAL;
        return;
    }

    context->error_cb = error_cb;
}

/**
 *
 * @brief the writer half of a message, or NULL when the request is not built yet
 *
 * frame[0] is the writer everywhere in practice, but the rest of the library
 * resolves it through is_writer rather than assuming, and the decoders are not
 * all forgiving about being handed the wrong half: modbusmq_tcp_frame_addr()
 * asserts on a reader. Resolve it the same way here.
 *
 * @param msg: message to inspect
 *
 * @return the writer frame, or NULL when neither half holds a built request
 */
static modbusmq_frame_t *
modbusmq_msg_writer(modbusmq_msg_t *msg)
{
    if (msg->frame[0].is_writer && msg->frame[0].length > 0)
    {
        return &msg->frame[0];
    }

    if (msg->frame[1].is_writer && msg->frame[1].length > 0)
    {
        return &msg->frame[1];
    }

    return NULL;
}

/**
 *
 * @brief build the "[req N slave S addr 0xAAAA]" prefix for an error line
 *
 * @param context: allocated context
 * @param msg: the message the error concerns
 *
 * @return pointer to a static buffer, never NULL
 */
const char *
modbusmq_msg_tag(modbusmq_context_t *context, modbusmq_msg_t *msg)
{
    static char
        tag[64];

    if (!context || !msg)
    {
        snprintf(tag, sizeof(tag), "[req ?]");
        return tag;
    }

    modbusmq_frame_t
        *writer = modbusmq_msg_writer(msg);

    //
    // A request that was never built has no slave or address to report — the
    // req_id alone still ties the line to the transaction.
    //
    if (!writer)
    {
        snprintf(tag, sizeof(tag), "[req %u]", msg->req_id);
        return tag;
    }

    snprintf(tag, sizeof(tag), "[req %u slave %d addr 0x%04X]",
             msg->req_id,
             modbusmq_frame_slave(context, writer),
             modbusmq_frame_addr(context, writer));

    return tag;
}

/**
 *
 * @brief allocate the next request id for this context
 *
 * @param context: allocated context
 *
 * @return a request id that has not been used before on this context
 */
static uint32_t
modbusmq_next_req_id(modbusmq_context_t *context)
{
    context->req_id_next++;

    // 0 reads as "never stamped" in a log line, so skip it on wrap
    if (context->req_id_next == 0)
    {
        context->req_id_next = 1;
    }

    return context->req_id_next;
}

#define MODBUSMQ_SLAVE_MISS_MAX        3    // timeouts in a row before a slave counts as unresponsive
#define MODBUSMQ_SLAVE_RETRY_FIRST_MS  1000 // first probe delay, doubled up to modbusmq.slave_retry_max_ms

static modbusmq_timer_t *
modbusmq_timer_find(modbusmq_context_t *context, int timer_id)
{
    for(modbusmq_timer_t *timer = context->timer_head; timer; timer = timer->next)
    {
        if (timer->timer_id == timer_id)
        {
            return timer;
        }
    }
    return NULL;
}

//
// A subscription poll of timer_id got an answer (answered = 1, an exception
// counts: the slave is alive) or timed out (answered = 0). Updates the backoff
// of every timer of that slave.
//
static void
modbusmq_slave_update(modbusmq_context_t *context, int timer_id, int answered)
{
    modbusmq_timer_t
        *timer = modbusmq_timer_find(context, timer_id);
    int
        retry_max = context->config ? context->config->modbusmq_slave_retry_max_ms : 0;

    if (!timer)
    {
        return;
    }

    int
        slave        = timer->slave,
        unresponsive = timer->unresponsive,
        misses       = timer->misses;
    uint32_t
        retry_ms     = timer->retry_ms;
    millitime_t
        now          = millitime();

    if (answered)
    {
        if (unresponsive)
        {
            modbusmq_logf(MODBUSMQ_LOG_INFO, "slave %d answers again, reading it normally\n", slave);
        }
        misses       = 0;
        unresponsive = 0;
        retry_ms     = 0;
    }
    else if (retry_max <= 0)
    {
        return;
    }
    else if (!unresponsive)
    {
        if (++misses < MODBUSMQ_SLAVE_MISS_MAX)
        {
            for(modbusmq_timer_t *t = context->timer_head; t; t = t->next)
            {
                if (t->slave == slave)
                {
                    t->misses = misses;
                }
            }
            return;
        }
        unresponsive = 1;
        retry_ms     = MODBUSMQ_MIN(MODBUSMQ_SLAVE_RETRY_FIRST_MS, (uint32_t)retry_max);
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "slave %d unresponsive after %d timeouts, probing it from every %u ms up to %d ms\n",
                      slave, misses, (unsigned)retry_ms, retry_max);
    }
    else
    {
        // a failed probe
        retry_ms = MODBUSMQ_MIN(retry_ms * 2, (uint32_t)retry_max);
    }

    for(modbusmq_timer_t *t = context->timer_head; t; t = t->next)
    {
        if (t->slave != slave)
        {
            continue;
        }
        // back from unresponsive: the device may have been swapped, read its once values again
        if (t->unresponsive && !unresponsive && t->is_once)
        {
            t->timer_next_time = now;
        }
        t->misses       = misses;
        t->unresponsive = unresponsive;
        t->retry_ms     = retry_ms;
        t->retry_at     = now + retry_ms;
    }
}

//
// May this timer be posted now? An unresponsive slave gets one probe per
// retry_ms; the probe holds back the slave's other timers until it resolves.
//
static int
modbusmq_slave_gate(modbusmq_context_t *context, modbusmq_timer_t *timer, millitime_t now)
{
    if (!timer->unresponsive)
    {
        return 1;
    }
    if (now < timer->retry_at)
    {
        return 0;
    }
    for(modbusmq_timer_t *t = context->timer_head; t; t = t->next)
    {
        if (t->slave == timer->slave)
        {
            t->retry_at = now + timer->retry_ms;
        }
    }
    return 1;
}

//
// ms left before the next request may go out. modbusmq.frame_delay_ms keeps the
// bus quiet after an answer or timeout: a slave still releasing its RS485
// driver misses a request sent straight after (krsand, 2026-10-17).
//
static millitime_t
modbusmq_frame_delay_left(modbusmq_context_t *context, millitime_t now)
{
    int
        delay = context->config ? context->config->modbusmq_frame_delay_ms : 0;

    if (delay <= 0 || now >= context->last_read_ms + (millitime_t)delay)
    {
        return 0;
    }
    return context->last_read_ms + (millitime_t)delay - now;
}

//
// modbusmq_raw_request(): hand the one line of reply to the caller and clear
// the slot first, so the callback may post the next request.
//
static void
modbusmq_raw_reply(modbusmq_context_t *context, const char *result)
{
    modbusmq_raw_reply_t
        cb = context->raw_cb;
    void
        *user = context->raw_user;
    char
        *text = context->raw_text;
    size_t
        len = strlen(text) + strlen(result) + 5;
    char
        *line = malloc(len);

    context->raw_cb   = NULL;
    context->raw_text = NULL;

    if (line)
    {
        snprintf(line, len, "%s -> %s", text, result);
        cb(context, line, user);
    }
    else
    {
        cb(context, "error out of memory", user);
    }
    free(line);
    free(text);
}

static int
modbusmq_raw_pending(modbusmq_context_t *context, const modbusmq_msg_t *msg)
{
    return context->raw_cb && msg->req_id == context->raw_req_id;
}

static void
modbusmq_raw_error(modbusmq_context_t *context, modbusmq_msg_t *msg, int error)
{
    char
        result[96];

    if (error == MODBUSMQ_ERR_EXCEPTION)
    {
        int
            code = modbusmq_frame_exception_code(context, &msg->frame[1]);
        snprintf(result, sizeof(result), "error exception %d %s", code, modbusmq_exception_string(code));
    }
    else
    {
        snprintf(result, sizeof(result), "error %s", modbusmq_strerror(error));
    }
    modbusmq_raw_reply(context, result);
}

// a complete answer: registers as hex words, bits as a 0/1 string, a write as ok
static void
modbusmq_raw_done(modbusmq_context_t *context, modbusmq_msg_t *msg)
{
    const uint8_t
        *data = modbusmq_frame_data(context, &msg->frame[1]);
    int
        n = context->raw_count;
    char
        *result = NULL;

    switch(context->raw_fc)
    {
    case 1:
    case 2:
        result = malloc(n + 1);
        if (result)
        {
            for(int i = 0; i < n; ++i)
            {
                result[i] = '0' + ((data[i / 8] >> (i % 8)) & 1);
            }
            result[n] = 0;
        }
        break;
    case 3:
    case 4:
        result = malloc(n * 7 + 1);
        if (result)
        {
            int
                pos = 0;
            result[0] = 0;
            for(int i = 0; i < n; ++i)
            {
                pos += snprintf(result + pos, 8, "%s0x%04X", i ? " " : "", (data[2 * i] << 8) | data[2 * i + 1]);
            }
        }
        break;
    default:
        modbusmq_raw_reply(context, "ok");
        return;
    }

    modbusmq_raw_reply(context, result ? result : "error out of memory");
    free(result);
}

/**
 *
 * @brief report a failed request to the caller, if it asked to hear about them
 *
 * @param context: allocated context
 * @param msg: the failed message
 * @param error: MODBUSMQ_ERR_* code describing what went wrong
 */
static void
modbusmq_report_error(modbusmq_context_t *context, modbusmq_msg_t *msg, int error)
{
    if (modbusmq_raw_pending(context, msg))
    {
        modbusmq_raw_error(context, msg, error);
        return;
    }

    if (msg->msg_id > 0 && (error == MODBUSMQ_ERR_TIMEOUT || error == MODBUSMQ_ERR_EXCEPTION))
    {
        modbusmq_slave_update(context, msg->msg_id, error == MODBUSMQ_ERR_EXCEPTION);
    }

    if (!context->error_cb)
    {
        return;
    }

    context->error_cb(context, msg, error);
}

/**
 *
 * @brief tell a rejected frame apart from a device that answered "no"
 *
 * Both arrive here the same way — modbusmq_check() refuses the response and
 * the stream is resynced — but they are not the same event. A corrupt frame
 * says something is wrong with the wiring; an exception reply says the device
 * heard the request perfectly well and declined it, and the caller writing a
 * setpoint needs to know which of the two it is looking at.
 *
 * @param context: allocated context
 * @param msg: the message whose response was refused
 *
 * @return MODBUSMQ_ERR_EXCEPTION or MODBUSMQ_ERR_PROTOCOL
 */
static int
modbusmq_reject_reason(modbusmq_context_t *context, modbusmq_msg_t *msg)
{
    if (context->cb.modbusmq_msg_exception(context, msg) > 0)
    {
        return MODBUSMQ_ERR_EXCEPTION;
    }

    return MODBUSMQ_ERR_PROTOCOL;
}

/**
 *
 * @brief connects to the device specified in the context
 * 
 * @param context: allocated context
 * @return 0 on success, < 0 on error
 */
int
modbusmq_connect(modbusmq_context_t *context)
{
    if (!context)
    {
        errno = EINVAL;
        return -1;
    }

    int
        rc = context->cb.modbusmq_connect(context);

    if (rc == 0)
    {
        //
        // A serial port can be opened part-way through someone else's frame,
        // or still hold bytes buffered from whoever had it before us. Neither
        // is a frame boundary, so drain before the first request goes out
        // instead of reading the first response through the leftovers.
        //
        context->resync_pending = 1;
    }

    return rc;
}

/**
 * 
 * @brief close connection
 * 
 * @param context: allocated context
 * @return 0 on success, < 0 on error
 */ 
int
modbusmq_close(modbusmq_context_t *context)
{
    if (!context)
    {
        errno = EINVAL;
        return -1;
    }

    close(context->fd);
    context->fd = -1;
    return 0;
}

/**
 *
 * @brief discard all in-flight/queued request-response message wrappers
 *
 * Does NOT touch registered subscription timers (context->timer_head) — only
 * the one-shot/in-progress message queue. Intended to be called after a
 * transport reconnect so stale, half-transmitted messages from the old
 * connection don't block subscription timers from re-arming fresh requests.
 *
 * @param context: allocated context
 * @return nothing
 */
void
modbusmq_reset_queue(modbusmq_context_t *context)
{
    if (!context)
    {
        errno = EINVAL;
        return;
    }

    modbusmq_msg_wrapper_t
        *elem = context->msg_wrapper_head;

    int dropped = 0;
    while (elem)
    {
        modbusmq_msg_wrapper_t *next = elem->next;

        //
        // Report each one on the way out instead of freeing it quietly.
        //
        // These are requests that were accepted and never sent. For a poll
        // that is harmless — the next cycle asks again. For a write it is
        // not: the caller was told the setpoint was queued, the device never
        // received it, and nothing anywhere said so. A dropped command has to
        // be as visible as one that timed out.
        //
        // The error callback below still sees every one; the log gets one summary line.
        //
        modbusmq_logf(MODBUSMQ_LOG_DEBUG, "%s queued request dropped, the connection was reset before it was sent. action: discard request\n",
                      modbusmq_msg_tag(context, &elem->msg));
        modbusmq_report_error(context, &elem->msg, MODBUSMQ_ERR_TRANSPORT);
        dropped++;

        free(elem);
        elem = next;
    }

    if (dropped > 0)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "connection lost: %d queued request%s dropped\n", dropped, dropped == 1 ? "" : "s");
    }

    context->msg_wrapper_head = NULL;

    // the device may have been swapped or reflashed: read the once values again
    modbusmq_once_rearm(context);
}

/**
 *
 * @brief reads every once input again on the next loop
 *
 * For a caller that lost the first replies, e.g. read before its MQTT connect.
 *
 * @param context: allocated context
 * @return nothing
 */
void
modbusmq_once_rearm(modbusmq_context_t *context)
{
    if (!context)
    {
        return;
    }
    for(modbusmq_timer_t *timer = context->timer_head; timer; timer = timer->next)
    {
        if (timer->is_once)
        {
            timer->timer_next_time = millitime();
        }
    }
}

/**
 * 
 * @brief maps errno into string
 *
 * Takes either one of the library's own MODBUSMQ_ERR_* codes or an errno, and
 * describes it. The two cannot collide: the library's codes are negative and an
 * errno is not, so the sign picks the namespace.
 *
 * Modbus exception codes from a device are a third, separate namespace — they
 * are small positive numbers that would collide with errno — and do not belong
 * here. Read those with modbusmq_frame_error_code().
 *
 * @param nerrno: a MODBUSMQ_ERR_* code, or an errno
 *
 * @return string description, never 0
 */ 
const char *
modbusmq_strerror(int nerrno)
{
    switch(nerrno)
    {
    case MODBUSMQ_ERR_TRANSPORT:
        return "connection lost";
    case MODBUSMQ_ERR_PROTOCOL:
        return "frame rejected, stream resynced";
    case MODBUSMQ_ERR_TIMEOUT:
        return "no response within frame timeout";
    case MODBUSMQ_ERR_EXCEPTION:
        return "device returned a Modbus exception";
    default:
        break;
    }

    return strerror(nerrno);
}


/**
 * 
 * @brief decodes and prints as much information as possible about a frame
 * 
 * @param context: allocated context
 * @param frame: frame to debug
 */
void
modbusmq_frame_debug(modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    (void)context;
    // the logger cuts a line at 255 bytes anyway, so a long frame ends early
    char
        azLine[256];
    size_t
        used;

    if (frame->xmit < 0)
    {
        modbusmq_logf(MODBUSMQ_LOG_INFO, "xmit = %d\n", frame->xmit);
        return;
    }

    int nxmit = frame->xmit;
    if (nxmit > MODBUSMQ_FRAME_MAX)
    {
        nxmit = MODBUSMQ_FRAME_MAX;
    }

    if (frame->is_writer)
    {
        used = snprintf(azLine, sizeof(azLine), "writer: xmit=%d length=%d ", frame->xmit, frame->length);
    }
    else
    {
        used = snprintf(azLine, sizeof(azLine), "reader: xmit=%d length=%d ", frame->xmit, frame->length);
    }

    for(int i = 0; i < nxmit && used < sizeof(azLine); ++i)
    {
        if (frame->is_writer)
        {
            used += snprintf(azLine + used, sizeof(azLine) - used, "[%.2X]", frame->buf[i]);
        }
        else
        {
            used += snprintf(azLine + used, sizeof(azLine) - used, "<%.2X>", frame->buf[i]);
        }
    }

    modbusmq_logf(MODBUSMQ_LOG_INFO, "%s\n", azLine);
}

/**
 * 
 * @brief read 2 bytes in order ab, and cast to float
 * 
 * @param data: 2 bytes data of ints
 *
 * @return float
 */ 
float
modbusmq_float_ab(const uint8_t *data)
{
    return (data[0] << 8 | data[1]);
}

/**
 * 
 * @brief read 2 bytes in order ba, and cast to float
 * 
 * @param data: 2 bytes data of ints
 *
 * @return float
 */ 
float
modbusmq_float_ba(const uint8_t *data)
{
    return (data[1] << 8 | data[0]);
}

/**
 * 
 * @brief reads out 2 bytes in ab order and converts to int
 * 
 * @param data: 2 bytes of data of ints
 * @return converted value
 */
int
modbusmq_read_int16_ab(const uint8_t *data)
{
    return (data[0] << 8 | data[1]);
}

/**
 *
 * @brief reads 2 bytes, high byte first, as a signed two's-complement value
 *
 * The signed counterpart of modbusmq_read_int16_ab(). Devices that report
 * temperatures need this: read unsigned, an ambient of -5.0 C arrives as
 * 65486 and scales to 6548.6 C rather than -5.0.
 *
 * @param data: 2 bytes
 * @return converted value, -32768..32767
 */
int
modbusmq_read_int16_ab_signed(const uint8_t *data)
{
    return (int16_t)((uint16_t)data[0] << 8 | data[1]);
}

/**
 *
 * @brief reads 2 bytes, low byte first, as a signed two's-complement value
 *
 * @param data: 2 bytes
 * @return converted value, -32768..32767
 */
int
modbusmq_read_int16_ba_signed(const uint8_t *data)
{
    return (int16_t)((uint16_t)data[1] << 8 | data[0]);
}

/**
 * 
 * @brief reads out 2 bytes in ba order and converts to int
 * 
 * @param data: 2 bytes of data of ints
 * @return converted value
 */
int
modbusmq_read_int16_ba(const uint8_t *data)
{
    return (data[1] << 8 | data[0]);
}

/**
 * 
 * @brief reads out 4 bytes in abcd order and combines to an int
 * 
 * @param data: 4 bytes buffer
 * @return int
 */ 
int32_t
modbusmq_read_int32_abcd(const uint8_t *data)
{
    uint8_t a, b, c, d;
    a = data[0] & 0xff;
    b = data[1] & 0xff;
    c = data[2] & 0xff;
    d = data[3] & 0xff;
    uint32_t value = (a << 24) | (b << 16) | (c << 8) | (d << 0);
    return value;
}

/**
 * 
 * @brief reads out 4 bytes in badc order and combines to an int
 * 
 * @param data: 4 bytes buffer
 * @return int
 */ 
int32_t
modbusmq_read_int32_badc(const uint8_t *data)
{
    uint8_t a, b, c, d;
    a = data[0] & 0xff;
    b = data[1] & 0xff;
    c = data[2] & 0xff;
    d = data[3] & 0xff;
    uint32_t value = (b << 24) | (a << 16) | (d << 8) | (c << 0);
    return value;
}

int32_t
modbusmq_read_int32_dcba(const uint8_t *data)
{
    int32_t i;
    uint8_t a, b, c, d;

    a = data[0];
    b = data[1];
    c = data[2];
    d = data[3];

    i = (d << 24) | (c << 16) | (b << 8) | (a << 0);

    return i;
}
    
/**
 * 
 * @brief reads out 4 bytes in abcd order and combines to an int then convert to float
 * 
 * @param data: 4 bytes buffer
 * @return float
 */ 
float
modbusmq_read_float_abcd(const uint8_t *data)
{
    float f;
    uint32_t i = modbusmq_read_int32_abcd(data);
    
    memcpy(&f, &i, 4);

    return f;
}

/**
 * 
 * @brief reads out 4 bytes in badc order and combines to an int then convert to float
 * 
 * @param data: 4 bytes buffer
 * @return float
 */ 
float
modbusmq_read_float_badc(const uint8_t *data)
{
    float f;
    uint32_t i = modbusmq_read_int32_badc(data);
    
    memcpy(&f, &i, 4);

    return f;
}

/**
 * 
 * @brief reads out 4 bytes in dcba order and combines to an int then convert to float
 * 
 * @param data: 4 bytes buffer
 * @return float
 */ 
float
modbusmq_read_float_dcba(const uint8_t *data)
{
    float f;
    uint32_t i = modbusmq_read_int32_dcba(data);
    
    memcpy(&f, &i, 4);

    return f;
}

/**
 * @brief reads out 4 bytes in cdab order (low word first) and combines to an int
 */
int32_t
modbusmq_read_int32_cdab(const uint8_t *data)
{
    uint32_t a = data[0], b = data[1], c = data[2], d = data[3];
    uint32_t value = (c << 24) | (d << 16) | (a << 8) | (b << 0);
    return (int32_t)value;
}

float
modbusmq_read_float_cdab(const uint8_t *data)
{
    float f;
    uint8_t a, b, c, d;
    a = data[0] & 0xff;
    b = data[1] & 0xff;
    c = data[2] & 0xff;
    d = data[3] & 0xff;
    uint32_t i = (c << 24) | (d << 16) | (a << 8) | (b << 0);
    memcpy(&f, &i, 4);
    return f;
}

/**
 *
 * @brief number of bytes a channel format occupies
 *
 * Returns 0 for a format whose width the device decides rather than the
 * format: an ASCII string, a run of BCD digits, a version with as many fields
 * as the vendor felt like. Those take their length from channel.length /
 * channel.nregisters, and a config that gives a text format neither is
 * rejected at parse time rather than guessing here.
 *
 * @param format: modbusmq_data_format_e value
 *
 * @return size in bytes, 0 when the format is variable-width
 */
int
modbusmq_format_size(int format)
{
    switch (format)
    {
        case modbusmq_data_format_a:
        case modbusmq_data_format_int8:
            return 1;
        case modbusmq_data_format_ab:
        case modbusmq_data_format_ba:
        case modbusmq_data_format_int16_ab:
        case modbusmq_data_format_int16_ba:
        case modbusmq_data_format_float_ba:
        case modbusmq_data_format_version_ab:
            return 2;

        case modbusmq_data_format_datetime_regs:
            return 12; // six registers, one field each

        case modbusmq_data_format_ascii_ab:
        case modbusmq_data_format_ascii_ba:
        case modbusmq_data_format_bcd_ab:
        case modbusmq_data_format_bcd_ba:
        case modbusmq_data_format_version_regs:
            return 0; // variable: see channel.length

        default:
            return 4;
    }
}

//
// Byte position of a register channel inside the response.
//
// channel->offset is measured from input->address, the datasheet's base for
// the block — in bytes, or in registers when input.offset_size is 2.
// address_offset shifts only the request, and does so in registers, so the
// response begins that many registers, two bytes each, past the base. The
// two live in different units, which is why the shift is converted before it
// is taken off rather than subtracted as-is.
//
static int
modbusmq_channel_byte_offset(const modbusmq_config_t *config, const modbusmq_input_t *input, const modbusmq_channel_t *channel)
{
    int
        offset_size = (config && config->offset_size > 0) ? config->offset_size : 1;

    return channel->offset * offset_size - input->address_offset * 2;
}

/**
 *
 * @brief check that a channel lies inside the data actually received
 *
 * A channel whose offset falls outside the response payload would otherwise
 * read the untouched tail of the frame buffer and decode as a clean 0, which is
 * indistinguishable from a real measurement of zero. Report it instead.
 *
 * @param context: allocated context
 * @param msg    : modbusmq message holding the response
 * @param input  : input definition
 * @param channel: channel definition
 *
 * @return 0 when the channel is readable, < 0 when it is out of range
 */
int
modbusmq_channel_in_range(struct modbusmq_context_t *context, modbusmq_msg_t *msg, const modbusmq_input_t *input, const modbusmq_channel_t *channel)
{
    if (!context || !msg || !input || !channel)
    {
        errno = EINVAL;
        return -1;
    }

    modbusmq_config_t
        *config = modbusmq_config_get();
    int
        nbytes = modbusmq_frame_nbytes(context, &msg->frame[1]);

    //
    // For a coil or discrete input, channel->offset counts coils rather than
    // bytes — the natural unit of that address space, the same way it counts
    // bytes for a register block. One response byte carries eight of them.
    //
    if (MODBUSMQ_TYPE_IS_BIT(input->type))
    {
        int
            bit = channel->offset - input->address_offset;

        if (bit < 0 || nbytes < 0 || (bit / 8) >= nbytes)
        {
            modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s channel %s: coil %d is outside the %d coils received. action: skip channel\n",
                          modbusmq_msg_tag(context, msg),
                          channel->topic ? channel->topic : "?",
                          bit, nbytes * 8);
            return -1;
        }

        return 0;
    }

    int
        offset = modbusmq_channel_byte_offset(config, input, channel);
    //
    // channel->length is the authority, not the format: a text channel's width
    // comes from the config, and asking the format for it would hand back 0 and
    // wave a 32-byte serial number through a bounds check it should fail. The
    // fallback keeps this honest for a channel built by hand rather than parsed.
    //
    int
        size   = channel->length > 0 ? channel->length : modbusmq_format_size(channel->format);

    if (offset < 0 || nbytes < 0 || offset + size > nbytes)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s channel %s: offset %d (+%d bytes) is outside the %d bytes received. action: skip channel\n",
                      modbusmq_msg_tag(context, msg),
                      channel->topic ? channel->topic : "?",
                      offset, size, nbytes);
        return -1;
    }

    return 0;
}

//
// modbusmq.na_value: does this 16-bit integer register hold the device's "no
// value" marker? Checked on the raw register, before add/mod/mul. Bit, 32-bit,
// float and text formats never match.
//
static int
modbusmq_channel_is_na(const modbusmq_config_t *config, const modbusmq_channel_t *channel, const uint8_t *data)
{
    if (!config || !config->has_na_value)
    {
        return 0;
    }

    switch(channel->format)
    {
    case modbusmq_data_format_ab:
    case modbusmq_data_format_int16_ab:
        return modbusmq_read_int16_ab(data) == config->modbusmq_na_value;
    case modbusmq_data_format_ba:
    case modbusmq_data_format_int16_ba:
        return modbusmq_read_int16_ba(data) == config->modbusmq_na_value;
    default:
        return 0;
    }
}

/**
 *
 * @brief converts data from msg using input and channel to get a float value
 * this is a utility function used to print default value in type of float for all channels
 *
 *
 * @param context: allocated context
 * @param msg    : modbusmq message
 * @param input  : input definition
 * @param channel: channel definition
 *
 * @return float value, NaN when the register holds modbusmq.na_value
 */
float
modbusmq_read_channel(modbusmq_context_t *context, modbusmq_msg_t *msg, const modbusmq_input_t *input, const modbusmq_channel_t *channel)
{
    modbusmq_config_t
        *config  = modbusmq_config_get();
    uint8_t
        *data    = modbusmq_frame_data(context, &msg->frame[1]);
    int
        offset = modbusmq_channel_byte_offset(config, input, channel);
    float
        f = 0;

    if (modbusmq_channel_in_range(context, msg, input, channel) != 0)
    {
        return 0;
    }

    //
    // A bit is not a number in a format, so it never reaches the format switch
    // below. Modbus packs coils eight to a byte, lowest address in the lowest
    // bit — so coil N of the response is bit N%8 of byte N/8.
    //
    // Scaling still applies: mul=-1 or add=1 is how an active-low alarm gets
    // published the right way round without a second config key for it.
    //
    if (MODBUSMQ_TYPE_IS_BIT(input->type))
    {
        int
            bit = channel->offset - input->address_offset;

        f = (data[bit / 8] >> (bit % 8)) & 0x01;
    }
    else if (modbusmq_channel_is_na(config, channel, data + offset))
    {
        return NAN;
    }
    else
    {
        switch(channel->format)
        {
        case modbusmq_data_format_float_abcd:  f = modbusmq_read_float_abcd(data + offset); break;
        case modbusmq_data_format_float_badc:  f = modbusmq_read_float_badc(data + offset); break;
        case modbusmq_data_format_float_dcba:  f = modbusmq_read_float_dcba(data + offset); break;
        case modbusmq_data_format_float_cdab:  f = modbusmq_read_float_cdab(data + offset); break;
        case modbusmq_data_format_ab:          f = modbusmq_read_int16_ab(data + offset); break;
        case modbusmq_data_format_ba:          f = modbusmq_read_int16_ba(data + offset);break;
        case modbusmq_data_format_int16_ab:    f = modbusmq_read_int16_ab_signed(data + offset); break;
        case modbusmq_data_format_int16_ba:    f = modbusmq_read_int16_ba_signed(data + offset); break;
        case modbusmq_data_format_abcd:        f = (int32_t)(uint32_t)modbusmq_read_int32_abcd(data + offset); break;
        case modbusmq_data_format_badc:        f = (int32_t)(uint32_t)modbusmq_read_int32_badc(data + offset); break;
        case modbusmq_data_format_uint32_abcd: f = (uint32_t)modbusmq_read_int32_abcd(data + offset); break;
        case modbusmq_data_format_uint32_badc: f = (uint32_t)modbusmq_read_int32_badc(data + offset); break;
        case modbusmq_data_format_cdab:        f = modbusmq_read_int32_cdab(data + offset); break;
        case modbusmq_data_format_uint32_cdab: f = (uint32_t)modbusmq_read_int32_cdab(data + offset); break;
        case modbusmq_data_format_a:           f = data[offset]; break;
        case modbusmq_data_format_int8:        f = (int8_t)data[offset]; break;
        default:
            modbusmq_logf(MODBUSMQ_LOG_ERROR, "channel %s: unhandled data format %d. action: skip channel\n",
                          channel->topic ? channel->topic : "?", (int)channel->format);
            return 0;
        }
    }

    f = (f + channel->add);
    if (channel->mod > 0)
    {
        f *= channel->mod;
    }
    else if (channel->mod < 0)
    {
        // mod is an int; negate after the conversion to float, since INT_MIN
        // has no positive counterpart to take the magnitude of
        f /= -(float)channel->mod;
    }
    if (channel->mul != 0)
    {
        f *= channel->mul;
    }
    
    return f;
}

/**
 *
 * @brief is this format a string rather than a number?
 *
 * The one predicate the whole text path branches on. See the block comment on
 * modbusmq_read_channel_text() in modbusmq.h for why these cannot simply be
 * decoded into the float every other format uses.
 *
 * @param format: modbusmq_data_format_e value
 *
 * @return 1 for a text format, 0 otherwise
 */
int
modbusmq_format_is_text(int format)
{
    switch (format)
    {
    case modbusmq_data_format_ascii_ab:
    case modbusmq_data_format_ascii_ba:
    case modbusmq_data_format_bcd_ab:
    case modbusmq_data_format_bcd_ba:
    case modbusmq_data_format_version_ab:
    case modbusmq_data_format_version_abcd:
    case modbusmq_data_format_version_regs:
    case modbusmq_data_format_date_ymd_abcd:
    case modbusmq_data_format_datetime_regs:
    case modbusmq_data_format_epoch32_abcd:
    case modbusmq_data_format_epoch32_badc:
    case modbusmq_data_format_epoch32_cdab:
        return 1;
    default:
        return 0;
    }
}

/**
 *
 * @brief is this format a point in time?
 *
 * Narrower than modbusmq_format_is_text(): these are the formats channel.timefmt
 * applies to, and the only ones where channel.add survives — on an epoch format
 * it is the epoch shift, the 946684800 seconds that turn a device counting from
 * 2000-01-01 into one counting from 1970-01-01.
 *
 * @param format: modbusmq_data_format_e value
 *
 * @return 1 for a time format, 0 otherwise
 */
int
modbusmq_format_is_time(int format)
{
    switch (format)
    {
    case modbusmq_data_format_date_ymd_abcd:
    case modbusmq_data_format_datetime_regs:
    case modbusmq_data_format_epoch32_abcd:
    case modbusmq_data_format_epoch32_badc:
    case modbusmq_data_format_epoch32_cdab:
        return 1;
    default:
        return 0;
    }
}

/**
 *
 * @brief is this an instant on the clock, rather than a date the device wrote down?
 *
 * An epoch count is a real instant and can be rendered in whatever timezone the
 * operator wants. A field-per-register date or datetime is wall-clock digits the
 * device reported with no timezone attached — converting those would invent an
 * offset nobody supplied, so they are printed exactly as read and channel.timezone
 * does not apply to them.
 *
 * @param format: modbusmq_data_format_e value
 *
 * @return 1 for an epoch format, 0 otherwise
 */
int
modbusmq_format_is_epoch(int format)
{
    return format == modbusmq_data_format_epoch32_abcd ||
           format == modbusmq_data_format_epoch32_badc ||
           format == modbusmq_data_format_epoch32_cdab;
}

//
// Byte i of a text field, in the order the format reads it.
//
// "ba" swaps the two bytes of every register, so byte i comes from i^1. A field
// with an odd length has a last byte with no partner to swap with, which is why
// the swapped index is range-checked rather than assumed.
//
static uint8_t
modbusmq_text_byte(const uint8_t *data, int length, int i, int swap)
{
    int
        j = swap ? (i ^ 1) : i;

    return data[(j < length) ? j : i];
}

//
// Strip the padding a device wrapped a string in.
//
// Leading and trailing spaces only — an interior space is part of the value
// ("PIXII BOX 3"), and a NUL never reaches here because the decoder drops those
// as it goes.
//
static int
modbusmq_text_trim(char *buf, int n)
{
    int
        start = 0;

    while (start < n && buf[start] == ' ')
    {
        start++;
    }

    while (n > start && buf[n-1] == ' ')
    {
        n--;
    }

    if (start > 0)
    {
        memmove(buf, buf + start, n - start);
        n -= start;
    }

    buf[n] = 0;

    return n;
}

//
// ASCII: two characters per register, high byte first unless swapped.
//
// A NUL is padding, not a terminator. Devices pad the tail of one field and
// occasionally the head of the next, and a decoder that stopped at the first
// NUL would drop everything behind it. Anything outside printable ASCII becomes
// '?' rather than being passed through — a garbled read must not be able to put
// control characters into an MQTT payload.
//
static int
modbusmq_text_ascii(const uint8_t *data, int length, int swap, char *buf, size_t len)
{
    int
        n = 0;

    for(int i = 0; i < length; ++i)
    {
        uint8_t
            c = modbusmq_text_byte(data, length, i, swap);

        if (c == 0)
        {
            continue;
        }

        if ((size_t)n + 1 >= len)
        {
            return -1;
        }

        buf[n++] = (c < 0x20 || c > 0x7E) ? '?' : (char)c;
    }

    buf[n] = 0;

    return modbusmq_text_trim(buf, n);
}

//
// Packed BCD: two decimal digits per byte, high nibble first.
//
// Leading zeros are kept. On a serial number they are part of the number, and
// the one place a BCD field is used is exactly where that matters.
//
// A nibble above 9 is not a digit, and a field full of them is a register that
// is not BCD at all — usually a config pointing at the wrong offset. Report it
// rather than publishing "1A:3F".
//
static int
modbusmq_text_bcd(const uint8_t *data, int length, int swap, char *buf, size_t len)
{
    int
        n = 0;

    if ((size_t)(length * 2 + 1) > len)
    {
        return -1;
    }

    for(int i = 0; i < length; ++i)
    {
        uint8_t
            c  = modbusmq_text_byte(data, length, i, swap);
        uint8_t
            hi = (c >> 4) & 0x0f;
        uint8_t
            lo = c & 0x0f;

        if (hi > 9 || lo > 9)
        {
            return -1;
        }

        buf[n++] = '0' + hi;
        buf[n++] = '0' + lo;
    }

    buf[n] = 0;

    return n;
}

//
// A version as fields joined by dots.
//
// stride is the width of one field: 1 for the byte-packed forms, 2 for
// version_regs, where the vendor gave each component a register of its own.
//
static int
modbusmq_text_version(const uint8_t *data, int length, int stride, char *buf, size_t len)
{
    int
        n = 0;

    for(int i = 0; i + stride <= length; i += stride)
    {
        unsigned
            field = (stride == 2) ? (unsigned)((data[i] << 8) | data[i+1]) : data[i];
        int
            rc = snprintf(buf + n, len - (size_t)n, "%s%u", n ? "." : "", field);

        if (rc < 0 || (size_t)(n + rc) >= len)
        {
            return -1;
        }

        n += rc;
    }

    return n;
}

//
// The strftime pattern a time channel prints with.
//
// The default carries a trailing Z for an epoch format, because that really is
// UTC unless the config asked for local time, and leaves it off for the
// field-per-register forms, where the device supplied digits and no timezone to
// go with them. Claiming UTC on those would be a guess dressed up as a fact.
//
static const char *
modbusmq_channel_timefmt(const modbusmq_channel_t *channel)
{
    if (channel->timefmt)
    {
        return channel->timefmt;
    }

    if (channel->format == modbusmq_data_format_date_ymd_abcd)
    {
        return MODBUSMQ_DATEFMT_DEFAULT;
    }

    if (modbusmq_format_is_epoch(channel->format) && !channel->localtime)
    {
        return MODBUSMQ_TIMEFMT_DEFAULT;
    }

    return MODBUSMQ_TIMEFMT_NAIVE;
}

//
// Reject a date the device cannot have meant before it reaches strftime, which
// would happily render month 47. A register block read at the wrong offset
// decodes to plausible-looking rubbish far more often than to an error, so this
// is the only thing standing between a misconfigured offset and a published
// timestamp somebody trusts.
//
static int
modbusmq_tm_valid(const struct tm *tm)
{
    return tm->tm_year >= 70 && tm->tm_year <= 1099 &&   // 1970..2999
           tm->tm_mon  >= 0  && tm->tm_mon  <= 11  &&
           tm->tm_mday >= 1  && tm->tm_mday <= 31  &&
           tm->tm_hour >= 0  && tm->tm_hour <= 23  &&
           tm->tm_min  >= 0  && tm->tm_min  <= 59  &&
           tm->tm_sec  >= 0  && tm->tm_sec  <= 60;       // 60: leap second
}

static int
modbusmq_text_strftime(const modbusmq_channel_t *channel, const struct tm *tm, char *buf, size_t len)
{
    if (!modbusmq_tm_valid(tm))
    {
        return -1;
    }

    //
    // strftime returns 0 both for a pattern that produced nothing and for one
    // that did not fit. Neither is a timestamp worth publishing.
    //
    size_t
        n = strftime(buf, len, modbusmq_channel_timefmt(channel), tm);

    return (n == 0) ? -1 : (int)n;
}

//
// An epoch count, rendered as a timestamp.
//
// channel->add lands here rather than in a key of its own: it is already
// defined as "added to the raw value before scaling", and shifting a device
// that counts from 2000-01-01 onto the Unix epoch is exactly that. The cast to
// int64_t before the add is what keeps a 2106-era count from wrapping on the
// way through.
//
static int
modbusmq_text_epoch(const modbusmq_channel_t *channel, uint32_t raw, char *buf, size_t len)
{
    time_t
        t = (time_t)((int64_t)raw + channel->add);
    struct tm
        tm;

    if (channel->localtime)
    {
        if (!localtime_r(&t, &tm))
        {
            return -1;
        }
    }
    else if (!gmtime_r(&t, &tm))
    {
        return -1;
    }

    return modbusmq_text_strftime(channel, &tm, buf, len);
}

/**
 *
 * @brief decode a text channel out of a response, straight to characters
 *
 * The string counterpart of modbusmq_read_channel(), and deliberately not a
 * branch inside it: that one returns a float, and the whole reason these
 * formats exist is that a float cannot hold them.
 *
 * A channel that cannot be decoded returns < 0 and is skipped by the caller
 * rather than published. Half a serial number, or a timestamp from a register
 * block read at the wrong offset, is worse than no message at all — a consumer
 * has no way to tell either of them from the real thing.
 *
 * @param context: allocated context
 * @param msg    : modbusmq message holding the response
 * @param input  : input definition
 * @param channel: channel definition
 * @param buf    : destination, MODBUSMQ_TEXT_MAX bytes
 * @param len    : size of buf
 *
 * @return characters written, < 0 (and logged) when the channel cannot be decoded
 */
int
modbusmq_read_channel_text(modbusmq_context_t *context, modbusmq_msg_t *msg, const modbusmq_input_t *input, const modbusmq_channel_t *channel, char *buf, size_t len)
{
    if (!context || !msg || !input || !channel || !buf || len == 0)
    {
        errno = EINVAL;
        return -1;
    }

    buf[0] = 0;

    if (!modbusmq_format_is_text(channel->format))
    {
        errno = EINVAL;
        return -1;
    }

    //
    // A bit input has no bytes to make characters out of. The config validator
    // refuses this combination, so reaching it means a caller built the channel
    // by hand.
    //
    if (MODBUSMQ_TYPE_IS_BIT(input->type))
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s channel %s: a text format cannot read a coil or discrete input. action: skip channel\n",
                      modbusmq_msg_tag(context, msg),
                      channel->topic ? channel->topic : "?");
        return -1;
    }

    if (modbusmq_channel_in_range(context, msg, input, channel) != 0)
    {
        return -1;
    }

    modbusmq_config_t
        *config = modbusmq_config_get();
    uint8_t
        *data   = modbusmq_frame_data(context, &msg->frame[1]) + modbusmq_channel_byte_offset(config, input, channel);
    int
        length  = channel->length;
    int
        rc      = -1;

    switch (channel->format)
    {
    case modbusmq_data_format_ascii_ab:
        rc = modbusmq_text_ascii(data, length, 0, buf, len);
        break;
    case modbusmq_data_format_ascii_ba:
        rc = modbusmq_text_ascii(data, length, 1, buf, len);
        break;
    case modbusmq_data_format_bcd_ab:
        rc = modbusmq_text_bcd(data, length, 0, buf, len);
        break;
    case modbusmq_data_format_bcd_ba:
        rc = modbusmq_text_bcd(data, length, 1, buf, len);
        break;
    case modbusmq_data_format_version_ab:
    case modbusmq_data_format_version_abcd:
        rc = modbusmq_text_version(data, length, 1, buf, len);
        break;
    case modbusmq_data_format_version_regs:
        rc = modbusmq_text_version(data, length, 2, buf, len);
        break;

    case modbusmq_data_format_date_ymd_abcd:
    {
        //
        // One 32-bit word: a uint16 year, then a byte each of month and day.
        //
        struct tm
            tm = { 0 };

        tm.tm_year = ((data[0] << 8) | data[1]) - 1900;
        tm.tm_mon  = data[2] - 1;
        tm.tm_mday = data[3];

        rc = modbusmq_text_strftime(channel, &tm, buf, len);
        break;
    }

    case modbusmq_data_format_datetime_regs:
    {
        //
        // Six registers, one field each, in the order a human writes them.
        //
        int
            field[6];

        for(int i = 0; i < 6; ++i)
        {
            field[i] = (data[i*2] << 8) | data[i*2 + 1];
        }

        struct tm
            tm = { 0 };

        tm.tm_year = field[0] - 1900;
        tm.tm_mon  = field[1] - 1;
        tm.tm_mday = field[2];
        tm.tm_hour = field[3];
        tm.tm_min  = field[4];
        tm.tm_sec  = field[5];

        rc = modbusmq_text_strftime(channel, &tm, buf, len);
        break;
    }

    case modbusmq_data_format_epoch32_abcd:
        rc = modbusmq_text_epoch(channel, (uint32_t)modbusmq_read_int32_abcd(data), buf, len);
        break;
    case modbusmq_data_format_epoch32_badc:
        rc = modbusmq_text_epoch(channel, (uint32_t)modbusmq_read_int32_badc(data), buf, len);
        break;
    case modbusmq_data_format_epoch32_cdab:
        rc = modbusmq_text_epoch(channel, (uint32_t)modbusmq_read_int32_cdab(data), buf, len);
        break;

    default:
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "channel %s: unhandled text format %d. action: skip channel\n",
                      channel->topic ? channel->topic : "?", (int)channel->format);
        return -1;
    }

    if (rc < 0)
    {
        buf[0] = 0;
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s channel %s: the %d bytes at offset %d are not valid for its format. action: skip channel\n",
                      modbusmq_msg_tag(context, msg),
                      channel->topic ? channel->topic : "?",
                      length, channel->offset);
        return -1;
    }

    return rc;
}

/**
 *
 * @brief decide, and count, the decimal places a channel value formats to
 *
 * An explicit channel.decimals always wins. Otherwise a bit channel (coil or
 * discrete input) has nothing to round, a float format is printed to 3 places
 * regardless of scaling, and an integer format follows its own mod divisor —
 * mod=-100 means the raw value is hundredths, so 2 decimals recovers exactly
 * what was divided out. A mod that does not divide evenly by a power of ten
 * still needs *some* precision, so that case falls back to 3 rather than 0,
 * which would round away everything mod just un-scaled.
 *
 * @param input  : input definition, for MODBUSMQ_TYPE_IS_BIT()
 * @param channel: channel definition
 *
 * @return decimal places to print
 */
static int
modbusmq_channel_decimals(const modbusmq_input_t *input, const modbusmq_channel_t *channel)
{
    if (channel->has_decimals)
    {
        return channel->decimals;
    }

    if (MODBUSMQ_TYPE_IS_BIT(input->type))
    {
        return 0;
    }

    if (channel->format == modbusmq_data_format_float_ba   ||
        channel->format == modbusmq_data_format_float_abcd ||
        channel->format == modbusmq_data_format_float_badc ||
        channel->format == modbusmq_data_format_float_dcba ||
        channel->format == modbusmq_data_format_float_cdab)
    {
        return 3;
    }

    if (channel->mod < 0)
    {
        //
        // Peel factors of 10 off -mod by integer division rather than
        // log10(): a float log10 of e.g. 1000 can land a hair under 3.0 and
        // round the wrong way, and mod is an int to begin with.
        //
        int
            remaining = -channel->mod;
        int
            tens = 0;

        while (remaining > 1 && remaining % 10 == 0)
        {
            remaining /= 10;
            tens++;
        }

        return (remaining == 1) ? tens : 3;
    }

    return 0;
}

/**
 *
 * @brief format an already-scaled channel value the way it should be printed/published
 *
 * See modbusmq_channel_decimals() for how the decimal count is chosen.
 *
 * @param input  : input definition
 * @param channel: channel definition
 * @param value  : the scaled value, as returned by modbusmq_read_channel()
 * @param buf    : destination buffer
 * @param len    : size of buf
 *
 * @return characters written (snprintf semantics), < 0 on bad arguments
 */
int
modbusmq_channel_format_value(const modbusmq_input_t *input, const modbusmq_channel_t *channel, float value, char *buf, size_t len)
{
    if (!input || !channel || !buf || len == 0)
    {
        errno = EINVAL;
        return -1;
    }

    // modbusmq.na_value: the device said it has no value
    if (isnan(value))
    {
        return snprintf(buf, len, "null");
    }

    int
        decimals = modbusmq_channel_decimals(input, channel);
    int
        n = snprintf(buf, len, "%.*f", decimals, value);

    //
    // A value that is exactly zero, or close enough to round to it at this
    // decimal count, can still carry a negative sign into the printed form
    // ("-0", "-0.000") — technically what the float holds, but it reads as a
    // sign flip that never happened. Strip the sign when every digit printed
    // is a zero.
    //
    if (n > 0 && buf[0] == '-')
    {
        int
            all_zero = 1;

        for (int i = 1; i < n; ++i)
        {
            if (buf[i] != '0' && buf[i] != '.')
            {
                all_zero = 0;
                break;
            }
        }

        if (all_zero)
        {
            memmove(buf, buf + 1, n); // shift left, NUL included
            n--;
        }
    }

    return n;
}

//
// Record a publish decision into the channel's runtime state. Shared by every
// "publish" exit of modbusmq_channel_publish_decide() below so the bookkeeping
// cannot drift out of step between them.
//
// FNV-1a, 32 bit
static uint32_t
modbusmq_text_hash(const char *text)
{
    uint32_t
        hash = 2166136261u;

    for(const unsigned char *p = (const unsigned char *)text; *p; ++p)
    {
        hash ^= *p;
        hash *= 16777619u;
    }
    return hash;
}

static void
modbusmq_channel_publish_record(const modbusmq_channel_t *channel, modbusmq_channel_state_t *state, float value, const char *text, millitime_t now_ms)
{
    if (modbusmq_format_is_text(channel->format))
    {
        state->last_text_hash = modbusmq_text_hash(text);
    }
    else
    {
        state->last_value = value;
    }
    state->last_publish_ms = now_ms;
    state->published       = 1;
}

// re-printing last_value gives exactly the text that was published
static int
modbusmq_channel_text_unchanged(const modbusmq_input_t *input, const modbusmq_channel_t *channel, const modbusmq_channel_state_t *state, const char *text)
{
    if (modbusmq_format_is_text(channel->format))
    {
        return modbusmq_text_hash(text) == state->last_text_hash;
    }

    char
        previous[MODBUSMQ_NUMBER_TEXT_MAX];

    if (modbusmq_channel_format_value(input, channel, state->last_value, previous, sizeof(previous)) < 0)
    {
        return 0;
    }
    return strcmp(text, previous) == 0;
}

/**
 *
 * @brief decide whether a channel value is worth publishing right now
 *
 * Order matters:
 *   1. never published before                    -> publish, nothing to compare to
 *   2. max_interval elapsed                       -> publish, this is the heartbeat
 *   3. inside min_interval                        -> suppress, too soon since the last publish
 *   4. on_change/min_change/min_change_rel active
 *      and the printed text is unchanged          -> suppress
 *   5. change below the min_change/min_change_rel
 *      threshold                                  -> suppress, not worth a message
 *   6. otherwise                                  -> publish
 *
 * "Unchanged" in step 4 is judged on text, not the float: two readings that
 * print identically at this channel's decimal count are the same value as far
 * as an MQTT subscriber can tell, so a raw value wobbling in the noise below
 * the last printed digit must not count as a change. min_change/min_change_rel
 * in step 5 are a magnitude gate instead, for a channel that wants to hold
 * back a real but small movement even though the text technically differs.
 *
 * min_change_rel is a fraction of the larger of the last and new magnitudes,
 * floored at 1.0 — without the floor a reading sitting near zero would need
 * an arbitrarily tiny absolute change to clear a relative threshold, which is
 * backwards from what "relative" is for.
 *
 * A changed value that arrives inside the min_interval window is dropped, not
 * queued for later: the next poll still compares against the last *published*
 * value and text (not the dropped one), so a real change is caught the first
 * time a poll lands outside the window rather than lost.
 *
 * On a publish decision this also updates the channel's entry in
 * input->state: last_value (or last_text_hash for a text format),
 * last_publish_ms and published. An input without state (one not built by
 * the parser) publishes every poll.
 *
 * @param input  : the channel's input, needed to re-print last_value
 * @param channel: channel definition and runtime state
 * @param value  : the scaled value just read
 * @param text   : that same value already formatted by modbusmq_channel_format_value()
 * @param now_ms : current time, from millitime()
 *
 * @return 1 = publish, 0 = suppress, < 0 on bad arguments
 */
int
modbusmq_channel_publish_decide(const modbusmq_input_t *input, const modbusmq_channel_t *channel, float value, const char *text, millitime_t now_ms)
{
    if (!input || !channel || !text)
    {
        errno = EINVAL;
        return -1;
    }

    int
        index = channel - input->channels;

    if (!input->state || index < 0 || index >= input->channel_max)
    {
        return 1;
    }

    modbusmq_channel_state_t
        *state = &input->state[index];

    if (!state->published)
    {
        modbusmq_channel_publish_record(channel, state, value, text, now_ms);
        return 1;
    }

    millitime_t
        since_publish = now_ms - state->last_publish_ms;

    if (channel->max_interval > 0 && since_publish >= (millitime_t)channel->max_interval)
    {
        modbusmq_channel_publish_record(channel, state, value, text, now_ms);
        return 1;
    }

    if (channel->min_interval > 0 && since_publish < (millitime_t)channel->min_interval)
    {
        return 0;
    }

    int
        change_gated = (channel->on_change || channel->min_change > 0 || channel->min_change_rel > 0);

    if (change_gated && modbusmq_channel_text_unchanged(input, channel, state, text))
    {
        return 0;
    }

    //
    // min_change and min_change_rel are magnitude gates, and a serial number
    // has no magnitude — the strcmp above is the entire comparison a text
    // channel gets. Applying the threshold anyway would measure the distance
    // between two values that are both permanently 0 and suppress every
    // publish after the first. The config validator rejects these keys on a
    // text channel, so this guard is the runtime half of a rule stated twice
    // on purpose.
    //
    if (!modbusmq_format_is_text(channel->format))
    {
        float
            ref = MODBUSMQ_MAX(fabsf(state->last_value), fabsf(value));
        float
            threshold = MODBUSMQ_MAX(channel->min_change, channel->min_change_rel * MODBUSMQ_MAX(1.0f, ref));

        if (threshold > 0 && fabsf(value - state->last_value) < threshold)
        {
            return 0;
        }
    }

    modbusmq_channel_publish_record(channel, state, value, text, now_ms);
    return 1;
}

/**
 *
 * @brief encode a raw value into wire bytes according to a data format
 *
 * The exact reverse of the byte orderings modbusmq_read_channel() decodes, and
 * nothing more: no scaling is applied here, so the value passed in is already a
 * raw register value. modbusmq_write_encode() is the one that undoes add/mod/mul;
 * modbusmq_server uses this directly to lay out its default values.
 *
 * @param format: one of enum modbusmq_data_format_e
 * @param value : raw value to encode
 * @param out   : at least 4 bytes of caller storage
 *
 * @return bytes written (1, 2 or 4), < 0 for a format that cannot be encoded
 */
int
modbusmq_encode_value(int format, double value, uint8_t *out)
{
    if (!out)
    {
        errno = EINVAL;
        return -1;
    }

    int
        length = modbusmq_format_size(format);

    if (length == 1)
    {
        out[0] = (uint8_t)((int)value & 0xff);
        return 1;
    }

    if (length == 2)
    {
        int
            ivalue = (int)(int64_t)value;

        switch (format)
        {
        case modbusmq_data_format_ab:
        case modbusmq_data_format_int16_ab: out[0] = (ivalue >> 8) & 0xff; out[1] = ivalue & 0xff; break;
        case modbusmq_data_format_ba:
        case modbusmq_data_format_int16_ba: out[1] = (ivalue >> 8) & 0xff; out[0] = ivalue & 0xff; break;
        default:
            return -1;
        }
        return 2;
    }

    if (length == 4)
    {
        uint32_t
            i;

        switch (format)
        {
        case modbusmq_data_format_float_abcd:
        case modbusmq_data_format_float_badc:
        case modbusmq_data_format_float_dcba:
        case modbusmq_data_format_float_cdab:
        {
            float f = value;
            memcpy(&i, &f, 4);
            break;
        }
        case modbusmq_data_format_abcd:
        case modbusmq_data_format_badc:
        case modbusmq_data_format_uint32_abcd:
        case modbusmq_data_format_uint32_badc:
        case modbusmq_data_format_cdab:
        case modbusmq_data_format_uint32_cdab:
            i = (uint32_t)(int64_t)value;
            break;
        default:
            return -1;
        }

        uint8_t
            a = (i >> 24) & 0xff,
            b = (i >> 16) & 0xff,
            c = (i >>  8) & 0xff,
            d =  i        & 0xff;

        switch (format)
        {
        case modbusmq_data_format_float_abcd:
        case modbusmq_data_format_abcd:
        case modbusmq_data_format_uint32_abcd:
            out[0] = a; out[1] = b; out[2] = c; out[3] = d;
            break;
        case modbusmq_data_format_float_badc:
        case modbusmq_data_format_badc:
        case modbusmq_data_format_uint32_badc:
            out[1] = a; out[0] = b; out[3] = c; out[2] = d;
            break;
        case modbusmq_data_format_float_dcba:
            out[3] = a; out[2] = b; out[1] = c; out[0] = d;
            break;
        case modbusmq_data_format_float_cdab:
        case modbusmq_data_format_cdab:
        case modbusmq_data_format_uint32_cdab:
            out[2] = a; out[3] = b; out[0] = c; out[1] = d;
            break;
        default:
            return -1;
        }
        return 4;
    }

    return -1;
}

//
// The write-side counterpart of modbusmq_text_byte(): place byte i of a text
// field where the format says it belongs.
//
static void
modbusmq_text_byte_put(uint8_t *out, int length, int i, int swap, uint8_t c)
{
    int
        j = swap ? (i ^ 1) : i;

    out[(j < length) ? j : i] = c;
}

//
// "1.2.3" back into the bytes or registers it came from. stride is 1 for the
// byte-packed version formats and 2 for version_regs, matching
// modbusmq_text_version().
//
static int
modbusmq_encode_version(const char *text, uint8_t *out, int length, int stride)
{
    const char
        *p = text;
    int
        i = 0;

    while (*p && i + stride <= length)
    {
        char
            *end = NULL;
        unsigned long
            v = strtoul(p, &end, 10);

        if (end == p)
        {
            return -1;
        }

        if (stride == 2)
        {
            out[i]   = (v >> 8) & 0xff;
            out[i+1] = v & 0xff;
        }
        else
        {
            if (v > 0xff)
            {
                return -1;
            }
            out[i] = (uint8_t)v;
        }

        i += stride;
        p  = end;

        if (*p == '.')
        {
            p++;
        }
        else if (*p)
        {
            return -1;
        }
    }

    //
    // Anything left over is a field that did not fit. Silently dropping it
    // would make the virtual server serve a version nobody configured.
    //
    return (*p == 0) ? length : -1;
}

/**
 *
 * @brief encode a channel's textual default into wire bytes
 *
 * The inverse of modbusmq_read_channel_text(), and the reason modbusmq_server
 * can serve a serial number at all: channel.value goes through strtod() for a
 * numeric channel, which turns "PIX-00123" into 0.
 *
 * The text is the wire content in its natural spelling, not the published
 * form — digits for bcd, "1.2.3" for a version, "2026-09-14" for a date, and a
 * plain second count for an epoch format. channel.add is *not* undone here: it
 * shifts the epoch on the way out, so a config that sets it wants the raw
 * count written unchanged and the shift applied when it is read back.
 *
 * @param channel: channel definition supplying format and length
 * @param text   : the default, as written in the config
 * @param out    : destination for channel->length bytes
 * @param len    : bytes available at out
 *
 * @return bytes written, < 0 when the text does not suit the format
 */
int
modbusmq_encode_text(const modbusmq_channel_t *channel, const char *text, uint8_t *out, size_t len)
{
    if (!channel || !text || !out)
    {
        errno = EINVAL;
        return -1;
    }

    int
        length = channel->length;

    if (length <= 0 || (size_t)length > len)
    {
        errno = EINVAL;
        return -1;
    }

    //
    // Clear first: every format below fills only as much as the text supplies,
    // and the padding it leaves behind has to be deterministic — a NUL for
    // ascii, a zero digit for bcd, an absent version field.
    //
    memset(out, 0, length);

    int
        swap = (channel->format == modbusmq_data_format_ascii_ba ||
                channel->format == modbusmq_data_format_bcd_ba);

    switch (channel->format)
    {
    case modbusmq_data_format_ascii_ab:
    case modbusmq_data_format_ascii_ba:
    {
        int
            n = (int)strlen(text);

        if (n > length)
        {
            return -1;
        }

        for(int i = 0; i < n; ++i)
        {
            modbusmq_text_byte_put(out, length, i, swap, (uint8_t)text[i]);
        }

        return length;
    }

    case modbusmq_data_format_bcd_ab:
    case modbusmq_data_format_bcd_ba:
    {
        int
            ndigit = (int)strlen(text);

        if (ndigit > length * 2)
        {
            return -1;
        }

        //
        // Right-aligned and zero-padded, which is how a BCD field of fixed
        // width holds a number shorter than itself.
        //
        int
            pad = length * 2 - ndigit;

        for(int i = 0; i < length; ++i)
        {
            uint8_t
                byte = 0;

            for(int half = 0; half < 2; ++half)
            {
                int
                    pos = i * 2 + half;
                char
                    c = (pos < pad) ? '0' : text[pos - pad];

                if (c < '0' || c > '9')
                {
                    return -1;
                }

                byte = (byte << 4) | (uint8_t)(c - '0');
            }

            modbusmq_text_byte_put(out, length, i, swap, byte);
        }

        return length;
    }

    case modbusmq_data_format_version_ab:
    case modbusmq_data_format_version_abcd:
        return modbusmq_encode_version(text, out, length, 1);
    case modbusmq_data_format_version_regs:
        return modbusmq_encode_version(text, out, length, 2);

    case modbusmq_data_format_date_ymd_abcd:
    {
        int
            y = 0, m = 0, d = 0;

        if (sscanf(text, "%d-%d-%d", &y, &m, &d) != 3)
        {
            return -1;
        }

        out[0] = (y >> 8) & 0xff;
        out[1] = y & 0xff;
        out[2] = (uint8_t)m;
        out[3] = (uint8_t)d;

        return 4;
    }

    case modbusmq_data_format_datetime_regs:
    {
        int
            field[6] = { 0 };

        if (sscanf(text, "%d-%d-%dT%d:%d:%d",
                   &field[0], &field[1], &field[2], &field[3], &field[4], &field[5]) != 6 &&
            sscanf(text, "%d-%d-%d %d:%d:%d",
                   &field[0], &field[1], &field[2], &field[3], &field[4], &field[5]) != 6)
        {
            return -1;
        }

        for(int i = 0; i < 6; ++i)
        {
            out[i*2]     = (field[i] >> 8) & 0xff;
            out[i*2 + 1] = field[i] & 0xff;
        }

        return 12;
    }

    case modbusmq_data_format_epoch32_abcd:
    case modbusmq_data_format_epoch32_badc:
    case modbusmq_data_format_epoch32_cdab:
    {
        char
            *end = NULL;
        unsigned long long
            v = strtoull(text, &end, 0);

        if (end == text || *end)
        {
            return -1;
        }

        int
            format = modbusmq_data_format_uint32_abcd;

        switch (channel->format)
        {
        case modbusmq_data_format_epoch32_badc: format = modbusmq_data_format_uint32_badc; break;
        case modbusmq_data_format_epoch32_cdab: format = modbusmq_data_format_uint32_cdab; break;
        default: break;
        }
        return modbusmq_encode_value(format, (double)v, out);
    }

    default:
        return -1;
    }
}

/**
 *
 * @brief undo one set of add/mod/mul and encode the result as Modbus registers
 *
 * The exact inverse of modbusmq_read_channel(), applied in reverse order: that
 * function computes (raw + add), then mod, then mul, so this one undoes mul,
 * then mod, then add. The order matters — add lands before scaling, not after.
 *
 * Arithmetic is done in double rather than float so that a 32-bit raw value
 * survives the round trip; float runs out of mantissa above 2^24.
 *
 * Out-of-range values are rejected rather than truncated. A setpoint that
 * silently wraps to a small number is worse than one that never gets written,
 * because the device accepts it without complaint.
 *
 * Not for coil writes: a coil carries no format and no scaling, so
 * modbusmq_frame_write_coil_bit() takes the on/off decision directly.
 *
 * @param context: allocated context (for logging only)
 * @param write  : write entry supplying format and scaling
 * @param value  : the value as published, in engineering units
 * @param regs   : filled with up to 2 register values in wire order
 *
 * @return number of registers to write (1 or 2), < 0 on error
 */
static int
modbusmq_encode_scaled(modbusmq_context_t *context, const char *name,
                       int format, int add, int mod, int mul,
                       double value, uint16_t *regs)
{
    (void)context;

    if (!isfinite(value))
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "write %s: value is not a finite number. action: skip write\n", name);
        return -1;
    }

    //
    // reverse of modbusmq_read_channel(): mul, then mod, then add
    //
    double
        raw = value;

    if (mul != 0)
    {
        raw /= mul;
    }
    if (mod > 0)
    {
        raw /= mod;
    }
    else if (mod < 0)
    {
        raw *= -(double)mod;
    }
    raw -= add;

    int
        is_float = (format == modbusmq_data_format_float_abcd ||
                    format == modbusmq_data_format_float_badc ||
                    format == modbusmq_data_format_float_dcba ||
                    format == modbusmq_data_format_float_cdab);

    if (!is_float)
    {
        double
            lo, hi;

        switch (format)
        {
        case modbusmq_data_format_int8:
            lo = -128.0;        hi = 127.0;
            break;
        case modbusmq_data_format_a:
            lo = 0.0;           hi = 255.0;
            break;
        case modbusmq_data_format_int16_ab:
        case modbusmq_data_format_int16_ba:
            lo = -32768.0;      hi = 32767.0;
            break;
        case modbusmq_data_format_ab:
        case modbusmq_data_format_ba:
            //
            // uint_ab/uint_ba read back as 0..65535. Accept the signed range
            // too and let it wrap into the same 16 bits, but refuse what fits
            // neither reading.
            //
            lo = -32768.0;      hi = 65535.0;
            break;
        case modbusmq_data_format_uint32_abcd:
        case modbusmq_data_format_uint32_badc:
        case modbusmq_data_format_uint32_cdab:
            lo = 0.0;           hi = 4294967295.0;
            break;
        default:
            lo = -2147483648.0; hi = 2147483647.0;
            break;
        }

        //
        // Round rather than truncate: 25.5 C scaled by mod=-10 comes out as
        // 254.99999... in binary floating point and must not become 254.
        //
        // Guarded before the cast, not after: a double far outside the range
        // has no defined conversion to int64_t, so anything that cannot
        // possibly round into range is left alone for the check below to
        // reject. Done with a cast rather than floor() so the library does
        // not need libm for one rounding.
        //
        if (raw >= lo - 1.0 && raw <= hi + 1.0)
        {
            raw = (raw < 0) ? -(double)(int64_t)(-raw + 0.5)
                            :  (double)(int64_t)( raw + 0.5);
        }

        if (raw < lo || raw > hi)
        {
            modbusmq_logf(MODBUSMQ_LOG_ERROR, "write %s: value %.6g scales to raw %.6g, outside [%.0f..%.0f] for this format. action: skip write\n",
                          name, value, raw, lo, hi);
            return -1;
        }
    }

    uint8_t
        buf[4] = {0};
    int
        nbytes = modbusmq_encode_value(format, raw, buf);

    if (nbytes != 2 && nbytes != 4)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "write %s: format %d cannot be written\n", name, (int)format);
        return -1;
    }

    //
    // The bytes are already in wire order, so pack them into registers as they
    // lie — that is what makes int_ba and the mixed-endian float layouts come
    // out right without a second byte-order table here.
    //
    regs[0] = (uint16_t)((buf[0] << 8) | buf[1]);
    if (nbytes == 4)
    {
        regs[1] = (uint16_t)((buf[2] << 8) | buf[3]);
    }

    return nbytes / 2;
}


/**
 *
 * @brief undo a write entry's scaling and encode the result as Modbus registers
 *
 * The single-value shape: the write entry itself carries the format and the
 * scaling, and one MQTT message sets one register or one pair of them.
 *
 * @param context: allocated context (for logging only)
 * @param write  : write entry supplying format and scaling
 * @param value  : the value as published, in engineering units
 * @param regs   : filled with up to 2 register values in wire order
 *
 * @return number of registers to write (1 or 2), < 0 on error
 */
int
modbusmq_write_encode(modbusmq_context_t *context, const modbusmq_write_t *write, double value, uint16_t *regs)
{
    if (!context || !write || !regs)
    {
        errno = EINVAL;
        return -1;
    }

    return modbusmq_encode_scaled(context,
                                  write->name ? write->name : (write->topic ? write->topic : "?"),
                                  write->format, write->add, write->mod, write->mul,
                                  value, regs);
}

/**
 *
 * @brief the same, for one channel of a block write
 *
 * A block channel carries its own format and scaling rather than the entry's,
 * because the whole point of a block is that the six registers being written
 * are six different things.
 *
 * @param context: allocated context (for logging only)
 * @param write  : the block write entry the channel belongs to
 * @param channel: channel supplying format and scaling
 * @param value  : the value as published, in engineering units
 * @param regs   : filled with up to 2 register values in wire order
 *
 * @return number of registers to write (1 or 2), < 0 on error
 */
int
modbusmq_write_channel_encode(modbusmq_context_t *context, const modbusmq_write_t *write,
                              const modbusmq_write_channel_t *channel, double value, uint16_t *regs)
{
    if (!context || !write || !channel || !regs)
    {
        errno = EINVAL;
        return -1;
    }

    const char
        *entry = write->name ? write->name : (write->topic ? write->topic : "?");
    char
        name[160];

    //
    // Name the channel and not just the entry. A block reporting one value in
    // six as out of range has to say which one, and an unnamed channel is
    // still findable by the number the config file gave it — which is its
    // position in the array, so there is no need to pass it in.
    //
    if (channel->name)
    {
        snprintf(name, sizeof(name), "%s.%s", entry, channel->name);
    }
    else if (write->channels)
    {
        snprintf(name, sizeof(name), "%s.channel.%d", entry, (int)(channel - write->channels) + 1);
    }
    else
    {
        snprintf(name, sizeof(name), "%s", entry);
    }

    return modbusmq_encode_scaled(context, name,
                                  channel->format, channel->add, channel->mod, channel->mul,
                                  value, regs);
}

/**
 *
 * @brief lay a block of values out as the registers of one function 16 write
 *
 * Every register of the block is written, which is the whole reason the config
 * validator refuses a block with a gap in it: a partially specified block would
 * have to be read before it could be written, and a read-modify-write across
 * two frames is not atomic on a bus the device is also being polled on. One
 * function 16 frame either lands whole or does not land at all.
 *
 * @param context: allocated context
 * @param write  : block write entry
 * @param values : one value per channel in channel order, in engineering units
 * @param nvalues: how many, or < 0 to use each channel's configured default
 * @param regs   : filled with write->naddress registers in wire order
 * @param nregs  : registers the caller has room for
 *
 * @return number of registers to write, < 0 on error
 */
int
modbusmq_write_encode_block(modbusmq_context_t *context, const modbusmq_write_t *write,
                            const double *values, int nvalues, uint16_t *regs, int nregs)
{
    if (!context || !write || !regs)
    {
        errno = EINVAL;
        return -1;
    }

    const char
        *name = write->name ? write->name : (write->topic ? write->topic : "?");

    if (write->channel_max <= 0 || !write->channels || write->naddress <= 0)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "write %s: not a block write\n", name);
        errno = EINVAL;
        return -1;
    }

    if (nregs < write->naddress)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "write %s: block is %d registers, caller has room for %d\n",
                      name, write->naddress, nregs);
        errno = EINVAL;
        return -1;
    }

    if (nvalues >= 0 && nvalues != write->channel_max)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "write %s: block takes %d values, payload carried %d. action: skip write\n",
                      name, write->channel_max, nvalues);
        return -1;
    }

    if (nvalues >= 0 && !values)
    {
        errno = EINVAL;
        return -1;
    }

    memset(regs, 0, write->naddress * sizeof(*regs));

    for(int c = 0; c < write->channel_max; ++c)
    {
        const modbusmq_write_channel_t
            *channel = &write->channels[c];
        double
            v;

        if (nvalues < 0)
        {
            //
            // The trigger form. A channel with no default leaves a hole in a
            // block that has to be written whole, so refuse the write rather
            // than send a zero nobody asked for into a fuse.
            //
            if (!channel->has_value)
            {
                modbusmq_logf(MODBUSMQ_LOG_ERROR, "write %s: channel %d has no value to fall back on, so there is nothing to trigger. action: skip write\n",
                              name, c+1);
                return -1;
            }
            v = channel->value;
        }
        else
        {
            v = values[c];
        }

        uint16_t
            enc[2] = {0};
        int
            n = modbusmq_write_channel_encode(context, write, channel, v, enc);

        if (n < 0)
        {
            return -1; // already logged, with the reason
        }

        //
        // Checked again rather than taken on trust from the validator: this
        // writes into the caller's array, and the cost of being sure is two
        // comparisons per channel.
        //
        int
            first = channel->offset / 2;

        if ((channel->offset % 2) != 0 || first < 0 || first + n > write->naddress)
        {
            modbusmq_logf(MODBUSMQ_LOG_ERROR, "write %s: channel %d at offset %d does not fit a %d-register block\n",
                          name, c+1, channel->offset, write->naddress);
            errno = EINVAL;
            return -1;
        }

        for(int i = 0; i < n; ++i)
        {
            regs[first + i] = enc[i];
        }
    }

    return write->naddress;
}

/**
 * 
 * @brief parse protocol:*hostname:port
 * 
 * example:
 * tcp:*localhost:port
 *
 * TODO: Avoid using strtok as this behaves differently on embedded platforms
 *
 * @param input-string: typically from argv that specifies how to connect to the device
 * @param connect: user allocated connect class that will be populated.
 *
 * @return 0 on success, < 0 on error
 */ 
int
modbusmq_parse_connect_string(const char *input_string, struct modbusmq_connect_t *connect)
{
    if (!input_string || !connect)
    {
        errno = EINVAL;
        return -1;
    }
    
    char
        azConnectString[200];

    char
        *ptr;

    memset(connect, 0, sizeof(modbusmq_connect_t));
    
    memset(azConnectString, 0, sizeof(azConnectString));
    strncpy(azConnectString, input_string, sizeof(azConnectString)-1);
    
    ptr = strtok(azConnectString, "://");
    if (!ptr)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "Invalid connect-string, missing protocol: %s\n", input_string);
        return -1;
    }
    if (strstr(ptr, "tcp"))
    {
        connect->connect_type = MODBUSMQ_CONNECT_TCP;
    }
    else if (strstr(ptr, "rtu"))
    {
        connect->connect_type = MODBUSMQ_CONNECT_RTU;
    }
    else if (strstr(ptr, "mqtt"))
    {
        connect->connect_type = MODBUSMQ_CONNECT_MQTT;
    }
    else
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "Unknown protocol in connect-string: %s\n", ptr);
        return -2; // unknown connect type
    }
    

    // for some reason, strtok does not work the same way on MIPS32 5.4.72

    if (connect->connect_type == MODBUSMQ_CONNECT_TCP)
    {
        int matched = sscanf(input_string, "tcp://%199[^:]:%d", connect->device, &connect->port);

        if (matched == 2)
        {
            return 0;
        }
        return -2;
    }
    else if (connect->connect_type == MODBUSMQ_CONNECT_RTU)
    {
        // rtu:///device:baud:stopbit:databits:parity
        int matched = sscanf(input_string, "rtu://%199[^:]:%d:%d:%d:%c", connect->device, &connect->baudrate, &connect->stopbit, &connect->databits, &connect->parity);
        
        if (modbusmq_debug)
        {
            modbusmq_logf(MODBUSMQ_LOG_DEBUG, "Device=%s\n", connect->device);
            modbusmq_logf(MODBUSMQ_LOG_DEBUG, "Baudrate=%d\n", connect->baudrate);
            modbusmq_logf(MODBUSMQ_LOG_DEBUG, "Stopbit=%d\n", connect->stopbit);
            modbusmq_logf(MODBUSMQ_LOG_DEBUG, "Databits=%d\n", connect->databits);
            modbusmq_logf(MODBUSMQ_LOG_DEBUG, "Parity=%c\n", connect->parity);
        }
        
        if (matched == 5)
        {
            return 0;
        }
        
        return -2;
    }
    else if (connect->connect_type == MODBUSMQ_CONNECT_MQTT)
    {

        int matched = sscanf(input_string, "mqtt://%199[^:]:%d", connect->device, &connect->port);

        if (modbusmq_debug)
        {
            modbusmq_logf(MODBUSMQ_LOG_DEBUG, "mqtt device = %s\n", connect->device);
            modbusmq_logf(MODBUSMQ_LOG_DEBUG, "mqtt port   = %d\n", connect->port);
        }

        //
        // Same contract as the tcp and rtu branches above: a string that does
        // not yield both a host and a port is a parse failure. Falling through
        // as success left port 0 behind and turned a typo into a confusing
        // connect error much later.
        //
        if (matched == 2)
        {
            return 0;
        }

        return -2;
    }
    else
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "Unknown protocol: %s\n", ptr);
        return -1;
    }
    return 0;
}


/**
 * 
 * @brief generic init of a frame 
 * 
 * @param context: allocated context
 * @param frame: the frame to init
 * @param function: which function to use
 * @param addr: address
 * @param naddr: number of addresses
 *
 * @return length of message on success, < 0 on error
 */ 
int
modbusmq_frame_init(modbusmq_context_t *context, modbusmq_frame_t *frame, int function, int addr, int naddr)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }

    // a bit overkill to memset all
    memset(frame, 0, sizeof(*frame));
    
    return context->cb.modbusmq_frame_init(context, frame, function, addr, naddr);
}

/**
 * 
 * @brief prepare a message for sending
 * 
 * @param context: allocated context
 * @param msg: the message to prepare
 *
 * @return 0 on success, < 0 on error
 */ 
int
modbusmq_msg_prepare(modbusmq_context_t *context, modbusmq_msg_t *msg)
{
    if (!context || !msg)
    {
        errno = EINVAL;
        return -1;
    }

    return context->cb.modbusmq_msg_prepare(context, msg);
}

/**
 *
 * @brief Whether a request is a broadcast that no device will answer.
 *
 * True only for an RTU write to slave 0. TCP has no broadcast, so a request
 * to unit id 0 there expects an answer like any other.
 *
 * @param context: allocated context
 * @param msg: message to check
 *
 * @return 1 broadcast, 0 not
 */
int
modbusmq_msg_broadcast(modbusmq_context_t *context, modbusmq_msg_t *msg)
{
    if (!context || !msg || !context->cb.modbusmq_msg_broadcast)
    {
        return 0;
    }

    return context->cb.modbusmq_msg_broadcast(context, msg);
}

/**
 * 
 * @brief get the slave id from a frame
 * 
 * @param context: allocated context
 * @param frame: the frame to parse for a slave id

 * @return the slave id, < 0 on error
 */
int
modbusmq_frame_slave(modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }
    
    return context->cb.modbusmq_frame_slave(context, frame);
}

/**
 * 
 * @brief get the transaction id for tcp frames
 * 
 * @param context: allocated context
 * @param frame: frame to decode
 *
 * @return transaction id or < 0 on error
 */ 
int
modbusmq_frame_transaction_id(modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }

    if (context->tcp)
    {
        return context->cb.modbusmq_tcp_frame_transaction_id(context, frame);
    }
    else if (context->rtu)
    {
        // RTU does not have transaction id
        return -1;
    }

    assert(0);
    return -1;
}


/**
 * 
 * @brief find the function in a frame
 * 
 * @param context: allocated context
 * @param frame: the frame to decode
 *
 * @return function or < 0 on error
 */ 
int
modbusmq_frame_function(modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }
    
    return context->cb.modbusmq_frame_function(context, frame);
}

/**
 * 
 * @brief get the error code from the frame (response)
 * 
 * @param context: allocated context
 * @param frame: frame to decode
 *
 * @return error code or < 0 on error
 */
int
modbusmq_frame_error_code(struct modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }

    return context->cb.modbusmq_frame_error_code(context, frame);
}

/**
 *
 * @brief the exception code of a response, or 0 when it is not an exception
 *
 * Unlike modbusmq_frame_error_code(), which hands back the byte at the code's
 * offset whatever happens to be there, this one first establishes that the
 * frame is a complete exception reply. That makes it safe to call on any
 * response, which is what an error callback needs: it is handed every failed
 * request, including the ones that failed for reasons no device ever saw.
 *
 * @param context: allocated context
 * @param frame: a response frame
 *
 * @return 1..255 exception code, 0 when this is not an exception reply
 */
int
modbusmq_frame_exception_code(struct modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return 0;
    }

    return context->cb.modbusmq_frame_exception(context, frame);
}

/**
 *
 * @brief name a Modbus exception code
 *
 * The codes defined by the specification, and nothing device-specific: a
 * vendor code above 6 is real and worth passing on as a number, but naming it
 * would be inventing a meaning.
 *
 * @param code: exception code from modbusmq_frame_exception_code()
 *
 * @return description, never 0
 */
const char *
modbusmq_exception_string(int code)
{
    switch (code)
    {
    case 0x01: return "illegal function";
    case 0x02: return "illegal data address";
    case 0x03: return "illegal data value";
    case 0x04: return "slave device failure";
    case 0x05: return "acknowledge, command accepted but not complete";
    case 0x06: return "slave device busy";
    case 0x08: return "memory parity error";
    case 0x0A: return "gateway path unavailable";
    case 0x0B: return "gateway target device failed to respond";
    default:   break;
    }

    return "unknown exception";
}


/**
 * 
 * @brief find the request address in a frame
 * 
 * @param context: allocated context
 * @param frame: frame to decode
 *
 * @return address  or < 0 on error
 */ 
int
modbusmq_frame_addr(modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }

    return context->cb.modbusmq_frame_addr(context, frame);
}

/**
 * 
 * @brief number of requested addresses
 * 
 * @param context: allocated context 
 * @return number of addresses, or < 0 on error
 */
int
modbusmq_naddr(modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }

    return context->cb.modbusmq_frame_naddr(context, frame);
}

/**
 * 
 * @brief number of bytes in the response
 * 
 * @param context: allocated context
 * @param frame: frame to decode
 *
 * @return number of bytes in response
 */ 
int
modbusmq_frame_nbytes(modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }

    return context->cb.modbusmq_frame_nbytes(context, frame);
}


/**
 * 
 * @brief return the data portion of a frame
 * 
 * @param context: allocated context
 * @param frame: frame to decode
 *
 * @return pointer to data or NULL on error
 */ 
uint8_t *
modbusmq_frame_data(modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return NULL;
    }

    return context->cb.modbusmq_frame_data(context, frame);
}

/**
 * 
 * @brief Function 01 (01hex) Read Coils
 * 
 * @param context: allocated context
 * @param frame: frame to encode
 * @param addr: request address 
 * @param nbits: request bits
 *
 * @return 0 on success or < 0 on error
 */ 
int
modbusmq_frame_read_coil_bits(modbusmq_context_t *context, modbusmq_frame_t *frame, int addr, int nbits)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }

    context->cb.modbusmq_read_coil_bits(context, frame, addr, nbits);

    return frame->length;
}

/**
 * 
 * @brief Function 02 (0x02) Read Discrete Inputs.
 * 
 * Builds a request frame for reading a contiguous range of discrete inputs
 * from the slave. The internal callback is used to encode the request into
 * the protocol-specific buffer layout.
 * 
 * @param context: allocated context
 * @param frame: frame to encode
 * @param addr: starting input address
 * @param nbits: number of input bits to read
 * 
 * @return frame length on success, < 0 on error
 */

int
modbusmq_frame_read_input_bits(modbusmq_context_t *context, modbusmq_frame_t *frame, int addr, int nbits)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }
    
    context->cb.modbusmq_read_input_bits(context, frame, addr, nbits);

    // header[*] + byte count[1] + number-of-bytes[1]
    //frame->res_length = context->header_length + 1 + nb;
    
    return frame->length;
}

/**
 * 
 * @brief Function 03 (0x03) Read Holding Registers.
 * 
 * Builds a request frame for reading a contiguous range of holding
 * registers from the slave. The internal callback encodes the request
 * into the frame buffer.
 * 
 * @param context: allocated context
 * @param frame: frame to encode
 * @param addr: starting register address
 * @param naddr: number of registers to read
 * 
 * @return frame length on success, < 0 on error
 */

int
modbusmq_frame_read_holding_registers(modbusmq_context_t *context, modbusmq_frame_t *frame, int addr, int naddr)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }
    
    context->cb.modbusmq_read_holding_registers(context, frame, addr, naddr);

    // header[*] + byte-count[1] - data
    //frame->res_length = context->header_length + 1 + naddr*2;
    
    return frame->length;
}

/**
 * 
 * @brief Function 04 (0x04) Read Input Registers.
 * 
 * Builds a request frame for reading a contiguous range of input registers
 * from the slave. The internal callback encodes the request into the frame
 * buffer.
 * 
 * @param context: allocated context
 * @param frame: frame to encode
 * @param addr: starting input register address
 * @param naddr: number of input registers to read
 * 
 * @return frame length on success, < 0 on error
 */
int
modbusmq_frame_read_input_registers(modbusmq_context_t *context, modbusmq_frame_t *frame, int addr, int naddr)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }
    
    context->cb.modbusmq_read_input_registers(context, frame, addr, naddr);

    // header[*] + byte count[1] + number-of-records * 2 (each record is 2 byte)
    //frame->res_length = context->header_length + 1 + naddr*2;

    return frame->length;
}


/**
 * 
 * @brief Function 05 (0x05) Write Single Coil.
 * 
 * Builds a request frame for writing a single coil at the specified
 * address. The value is encoded as Modbusmq ON/OFF according to the
 * protocol rules.
 * 
 * @param context: allocated context
 * @param frame: frame to encode
 * @param addr: coil address to write
 * @param value: coil value (0 = OFF, non-zero = ON)
 * 
 * @return frame length on success, < 0 on error
 */

int
modbusmq_frame_write_coil_bit(modbusmq_context_t *context, modbusmq_frame_t *frame, int addr, int value)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }

    context->cb.modbusmq_write_coil_bit(context, frame, addr, value);
    //frame->res_length = frame->frame[index].buf_length;
    
    return frame->length;
}


/**
 * 
 * @brief Function 06 (0x06) Write Single Register.
 * 
 * Builds a request frame for writing a single holding register at the
 * specified address. The internal callback encodes the 16-bit value into
 * the frame buffer.
 * 
 * @param context: allocated context
 * @param frame: frame to encode
 * @param addr: register address to write
 * @param value: 16-bit register value
 * 
 * @return frame length on success, < 0 on error
 */

int
modbusmq_frame_write_register(modbusmq_context_t *context, modbusmq_frame_t *frame, int addr, int value)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }
    
    context->cb.modbusmq_write_register(context, frame, addr, value);

    //frame->res_length = frame->frame[index].buf_length;
    return frame->length;
}

/**
 * 
 * @brief Function 15 (0x0F) Write Multiple Coils.
 * 
 * Builds a request frame for writing a contiguous series of coils starting
 * at the given address. The coil states are provided as packed bits in the
 * supplied buffer.
 * 
 * @param context: allocated context
 * @param frame: frame to encode
 * @param addr: starting coil address
 * @param nbits: number of coils to write
 * @param bits: pointer to packed coil states (LSB-first)
 * 
 * @return frame length on success, < 0 on error
 */

int
modbusmq_frame_write_coil_bits(modbusmq_context_t *context, modbusmq_frame_t *frame, int addr, int nbits, const uint8_t *bits)
{
    if (!context || !frame || !bits)
    {
        errno = EINVAL;
        return -1;
    }

    //
    // Modbus caps a single coil write at 1968 coils (246 payload bytes). The
    // cap also keeps the packing loop below inside frame->buf, which is
    // MODBUSMQ_FRAME_MAX and was previously written without any bound.
    //
    if (nbits <= 0 || nbits > 1968)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "write coils: %d coils is outside 1..1968\n", nbits);
        errno = EINVAL;
        return -1;
    }

    int
        nb = (nbits / 8) + (nbits % 8 ? 1 : 0);

    context->cb.modbusmq_write_coil_bits(context, frame, addr, nbits, bits);

    if (frame->length + 1 + nb > MODBUSMQ_FRAME_MAX)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "write coils: %d coils does not fit a frame\n", nbits);
        errno = EINVAL;
        return -1;
    }

    // number of bytes
    frame->buf[frame->length++] = nb;

    //
    // One byte of `bits` per coil, non-zero meaning on — the same shape
    // libmodbus uses, and far easier to get right than hand-packed bits.
    //
    // Packed low bit first: Modbus numbers coils from the least significant
    // bit up, so the coil at `addr` is bit 0 of the first byte. This used to
    // pack from the high bit down, which set entirely the wrong coils.
    //
    // The loop is bounded by nbits rather than by nb*8. Running the inner loop
    // a full 8 times per byte read past the end of the caller's array whenever
    // nbits was not a multiple of 8 — three coils read eight bytes.
    //
    for(int ibyte = 0; ibyte < nb; ++ibyte)
    {
        uint8_t
            byte = 0;

        for(int ibit = 0; ibit < 8; ++ibit)
        {
            int
                icoil = ibyte * 8 + ibit;

            if (icoil >= nbits)
            {
                break; // trailing bits of the last byte are padding, and zero
            }

            byte |= (bits[icoil] ? 1 : 0) << ibit;
        }

        frame->buf[frame->length++] = byte;
    }

    return frame->length;
}


/**
 * 
 * @brief Function 16 (0x10) Write Multiple Registers.
 * 
 * Builds a request frame for writing a contiguous series of holding
 * registers starting at the given address. The values array contains the
 * 16-bit register values in host order which are encoded into the frame.
 * 
 * @param context: allocated context
 * @param frame: frame to encode
 * @param addr: starting register address
 * @param naddr: number of registers to write
 * @param values: pointer to naddr 16-bit register values
 * 
 * @return frame length on success, < 0 on error
 */

int
modbusmq_frame_write_registers(modbusmq_context_t *context, modbusmq_frame_t *frame, int addr, int naddr, const uint16_t *values)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }
    
    //
    // Modbus caps a single register write at 123 registers, which also keeps
    // the copy below inside frame->buf. naddr is caller-supplied and used to
    // be trusted unchecked.
    //
    if (naddr <= 0 || naddr > 123 || !values)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "write registers: %d registers is outside 1..123\n", naddr);
        errno = EINVAL;
        return -1;
    }

    context->cb.modbusmq_write_registers(context, frame, addr, naddr, values);

    if (frame->length + 1 + naddr * 2 > MODBUSMQ_FRAME_MAX)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "write registers: %d registers does not fit a frame\n", naddr);
        errno = EINVAL;
        return -1;
    }

    // data-length: is number of records * 2 
    frame->buf[frame->length++] = naddr*2; 

    
    for(int i = 0; i < naddr; ++i)
    {
        frame->buf[frame->length++] = values[i] >> 8;
        frame->buf[frame->length++] = values[i] & 0x00ff;
    }

    // response: header[*] + address[2] + naddr[2]
    //frame->res_length = context->header_length + 2 + 2;

    return frame->length;
}



/**
 * 
 * @brief Function 22 (0x16) Mask Write Register.
 * 
 * Builds a request frame for a mask write operation on a single holding
 * register. The AND- and OR-masks are encoded according to the Modbusmq
 * mask write semantics.
 * 
 * @param context: allocated context
 * @param frame: frame to encode
 * @param addr: register address to modify
 * @param and_mask: AND mask applied to the current register value
 * @param or_mask: OR mask applied after the AND operation
 * 
 * @return frame length on success, < 0 on error
 */

int
modbusmq_frame_write_mask_registers( struct modbusmq_context_t *context, modbusmq_frame_t *frame, int addr, int and_mask, int or_mask)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }
    
    context->cb.modbusmq_write_mask_registers(context, frame, addr, and_mask, or_mask);

    //
    // The transport laid down the address and the AND-mask; only the OR-mask
    // is left. Both used to be appended here on top of what the transport had
    // already written, so the frame carried each mask twice.
    //
    frame->buf[frame->length++] = or_mask >> 8;
    frame->buf[frame->length++] = or_mask & 0x00ff;

    return frame->length;
}


#define MODBUSMQ_MSG_POST      1
#define MODBUSMQ_MSG_SUBSCRIBE  2

/**
 *
 * @brief Internal helper to enqueue a Modbusmq message.
 *
 * Allocates a new modbusmq_msg_wrapper_t and copies the message into it.
 * A subscription (MODBUSMQ_MSG_SUBSCRIBE) is appended to the tail of the
 * context message queue, same as always. A one-shot write (MODBUSMQ_MSG_POST)
 * instead jumps ahead of every already-queued poll -- see the MODBUSMQ_MSG_POST
 * branch below for why, and why it still never overtakes the current head or
 * another already-queued write.
 *
 * @param context: allocated context
 * @param msg: message to enqueue
 * @param flags: message flags (e.g. MODBUSMQ_MSG_POST, MODBUSMQ_MSG_SUBSCRIBE)
 *
 * @return 0 on success, < 0 on error
 */

int
modbusmq_post_internal(modbusmq_context_t *context, modbusmq_msg_t *msg, int flags)
{

    modbusmq_msg_wrapper_t
        *wrapper = (modbusmq_msg_wrapper_t *)malloc(sizeof(modbusmq_msg_wrapper_t));
    if (!wrapper)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "Unable to allocate message wrapper\n");
        return -1;
    }

    //
    // Stamp before the copy so the caller's message — for a subscription, the
    // timer's template — carries the same id as the queued one.
    //
    msg->req_id = modbusmq_next_req_id(context);

    memset(wrapper, 0, sizeof(modbusmq_msg_wrapper_t));
    memcpy(&wrapper->msg, msg, sizeof(modbusmq_msg_t));

    modbusmq_msg_prepare(context, &wrapper->msg);

    wrapper->flags        = flags;

    if (!context->msg_wrapper_head)
    {
        context->msg_wrapper_head = wrapper;
    }
    else if (flags == MODBUSMQ_MSG_POST)
    {
        //
        // A write's own answer usually matters to something waiting on it
        // right now, so it should not sit behind a whole cycle of telemetry
        // reads on a shared bus. Splice in right after the last already-
        // queued write (several writes posted in a row still go out in the
        // order they were posted) and ahead of the first queued poll found
        // after that point. Never touches the current head itself, whatever
        // its own type -- the head may already be mid-transmission, and
        // reordering it out from under itself would corrupt that request.
        //
        modbusmq_msg_wrapper_t
            *prev = context->msg_wrapper_head;

        while (prev->next && prev->next->flags == MODBUSMQ_MSG_POST)
        {
            prev = prev->next;
        }

        wrapper->next = prev->next;
        prev->next    = wrapper;
    }
    else
    {
        modbusmq_msg_wrapper_t
            *last = context->msg_wrapper_head;
        while(last && last->next)
            last = last->next;

        last->next = wrapper;
    }

    return 0;
}

/**
 * 
 * @brief Post an asynchronous Modbusmq message for transmission.
 * 
 * Performs basic argument validation and enqueues the message for later
 * processing using modbusmq_post_internal() with MODBUSMQ_MSG_POST semantics.
 * A post is queued ahead of every waiting subscription poll, behind the
 * in-flight head and any earlier posts.
 * 
 * @param context: allocated context
 * @param msg: message to post
 * 
 * @return 0 on success, < 0 on error
 */
int
modbusmq_post(modbusmq_context_t *context, modbusmq_msg_t *msg)
{
    if (!context || !msg)
    {
        errno = EINVAL;
        return -1;
    }

    return modbusmq_post_internal(context, msg, MODBUSMQ_MSG_POST);
}

// one number of a raw request: 1 parsed, 0 end of text, -1 not a number
static int
modbusmq_raw_number(const char **p, long *value)
{
    char
        *end;

    *p += strspn(*p, " \t");
    if (**p == 0)
    {
        return 0;
    }
    *value = strtol(*p, &end, 0);
    if (end == *p || (*end != 0 && *end != ' ' && *end != '\t'))
    {
        return -1;
    }
    *p = end;
    return 1;
}

static void
modbusmq_raw_refuse(modbusmq_context_t *context, const char *text, const char *reason, modbusmq_raw_reply_t reply_cb, void *user)
{
    size_t
        len = strlen(text) + strlen(reason) + 20;
    char
        *line = malloc(len);

    if (!line)
    {
        reply_cb(context, "error out of memory", user);
        return;
    }
    snprintf(line, len, "%s -> error refused %s", text, reason);
    reply_cb(context, line, user);
    free(line);
}

/**
 *
 * @brief post a raw request given as text, see modbusmq.h
 *
 * @param context : allocated context
 * @param text    : "[@tag] slave fc addr n" or "[@tag] slave fc addr v1 [v2 ...]"
 * @param reply_cb: called once with the reply line, possibly before this returns
 * @param user    : handed to reply_cb
 *
 * @return 0 when posted, < 0 when refused
 */
int
modbusmq_raw_request(modbusmq_context_t *context, const char *text, modbusmq_raw_reply_t reply_cb, void *user)
{
    if (!context || !text || !reply_cb)
    {
        errno = EINVAL;
        return -1;
    }

    // the request without surrounding whitespace is what the reply echoes
    const char
        *start = text + strspn(text, " \t\r\n");
    size_t
        n = strlen(start);
    while (n > 0 && strchr(" \t\r\n", start[n - 1]))
    {
        n--;
    }
    char
        *echo = malloc(n + 1);
    if (!echo)
    {
        reply_cb(context, "error out of memory", user);
        return -1;
    }
    memcpy(echo, start, n);
    echo[n] = 0;

    const char
        *p = echo,
        *reason = NULL;
    long
        slave,
        fc,
        addr,
        value,
        count = 0;
    uint16_t
        values[123];
    uint8_t
        bits[16];
    int
        nvalues = 0,
        rc = 0,
        writes = context->config && context->config->raw_write,
        saved_slave = context->slave_id;
    modbusmq_msg_t
        msg;

    if (context->raw_cb)
    {
        reason = "busy, one request at a time";
        goto refuse;
    }

    // a tag is only echoed
    if (*p == '@')
    {
        p += strcspn(p, " \t");
    }

    if (modbusmq_raw_number(&p, &slave) != 1 || modbusmq_raw_number(&p, &fc) != 1 || modbusmq_raw_number(&p, &addr) != 1)
    {
        reason = "expected slave fc addr";
        goto refuse;
    }
    while ((rc = modbusmq_raw_number(&p, &value)) == 1)
    {
        if (nvalues == 123)
        {
            reason = "more than 123 values";
            goto refuse;
        }
        if (value < -32768 || value > 0xFFFF)
        {
            reason = "value outside 16 bits";
            goto refuse;
        }
        values[nvalues++] = (uint16_t)value;
    }
    if (rc < 0)
    {
        reason = "not a number";
        goto refuse;
    }
    if (slave < 0 || slave > 247 || addr < 0 || addr > 0xFFFF)
    {
        reason = "slave 0-247, addr 0-0xFFFF";
        goto refuse;
    }
    // Polarium connects and disconnects packs with a broadcast write
    if (slave == 0 && !writes)
    {
        reason = "slave 0 is broadcast, needs modbusmq.raw_write = 1";
        goto refuse;
    }

    memset(&msg, 0, sizeof(msg));
    modbusmq_set_slave(context, (int)slave);

    switch(fc)
    {
    case 1:
    case 2:
    case 3:
    case 4:
        count = nvalues == 1 ? values[0] : 0;
        if (nvalues != 1 || count < 1 || count > 2000 || (fc >= 3 && count > 125) || slave == 0)
        {
            reason = "a read takes one count, 1-2000 bits or 1-125 registers, and no broadcast";
            break;
        }
        if (fc == 1)
        {
            rc = modbusmq_frame_read_coil_bits(context, &msg.frame[0], (int)addr, (int)count);
        }
        else if (fc == 2)
        {
            rc = modbusmq_frame_read_input_bits(context, &msg.frame[0], (int)addr, (int)count);
        }
        else if (fc == 3)
        {
            rc = modbusmq_frame_read_holding_registers(context, &msg.frame[0], (int)addr, (int)count);
        }
        else
        {
            rc = modbusmq_frame_read_input_registers(context, &msg.frame[0], (int)addr, (int)count);
        }
        break;
    case 5:
    case 6:
    case 15:
    case 16:
        if (!writes)
        {
            reason = "writes need modbusmq.raw_write = 1";
            break;
        }
        if (nvalues < 1 || (fc <= 6 && nvalues != 1))
        {
            reason = "fc 5 and 6 take one value, fc 15 and 16 one or more";
            break;
        }
        if (fc == 5)
        {
            rc = modbusmq_frame_write_coil_bit(context, &msg.frame[0], (int)addr, values[0] != 0);
        }
        else if (fc == 6)
        {
            rc = modbusmq_frame_write_register(context, &msg.frame[0], (int)addr, values[0]);
        }
        else if (fc == 15)
        {
            memset(bits, 0, sizeof(bits));
            for(int i = 0; i < nvalues; ++i)
            {
                bits[i / 8] |= (values[i] != 0) << (i % 8);
            }
            rc = modbusmq_frame_write_coil_bits(context, &msg.frame[0], (int)addr, nvalues, bits);
        }
        else
        {
            rc = modbusmq_frame_write_registers(context, &msg.frame[0], (int)addr, nvalues, values);
        }
        break;
    default:
        reason = "fc must be 1-6, 15 or 16";
        break;
    }

    modbusmq_set_slave(context, saved_slave);

    if (!reason && rc < 0)
    {
        reason = "frame could not be built";
    }
    if (!reason && modbusmq_post(context, &msg) < 0)
    {
        reason = "could not be queued";
    }
    if (reason)
    {
        goto refuse;
    }

    context->raw_cb     = reply_cb;
    context->raw_user   = user;
    context->raw_text   = echo;
    context->raw_req_id = msg.req_id;
    context->raw_count  = (uint16_t)count;
    context->raw_fc     = (uint8_t)fc;
    return 0;

refuse:
    modbusmq_raw_refuse(context, echo, reason, reply_cb, user);
    free(echo);
    return -1;
}

/**
 * 
 * @brief Validate a Modbusmq message before sending.
 * 
 * Delegates to the registered modbusmq_msg_check() callback to verify that
 * the message is consistent with the current configuration and protocol
 * rules.
 * 
 * @param context: allocated context
 * @param msg: message to validate
 * 
 * @return 0 on success, < 0 on validation error
 */
int
modbusmq_check(modbusmq_context_t *context, modbusmq_msg_t *msg)
{
    if (!context || !msg)
    {
        errno = EINVAL;
        return -1;
    }

    return context->cb.modbusmq_msg_check(context, msg);

    assert(0);
    return -1;
}

/**
 * 
 * @brief Verify that the request and response headers are consistent.
 * 
 * Checks that the message contains a valid request and, if applicable,
 * an associated response frame with matching header information according
 * to the current Modbusmq transport (TCP/RTU).
 * 
 * @param context: allocated context
 * @param msg: message containing request/response frames
 * 
 * @return 0 on success, < 0 on error
 */

int
modbusmq_check_header(modbusmq_context_t *context, modbusmq_msg_t *msg)
{
    if (!context || !msg)
    {
        assert(0);
        errno = EINVAL;
        return -1;
    }

    return context->cb.modbusmq_msg_check_header(context, msg);

    assert(0);
    return -1;
}


/**
 * 
 * @brief Allocate and return a unique timer identifier.
 * 
 * Returns a monotonically increasing integer that can be used to identify
 * individual subscription timers attached to the context.
 * 
 * @return unique timer id (> 0)
 */
int
modbusmq_timer_id()
{
    static int timer_id = 0;

    timer_id++;
    return timer_id;
}

    
/**
 *
 * @brief Find the config input a request reads.
 *
 * Matches on slave, function and address the way modbusmq_handle_msg() does,
 * and returns the first match.
 *
 * @param context: allocated context, with a config set
 * @param msg: request to look up; frame[0] is the request frame
 *
 * @return the input, or NULL when no input describes this request
 */
static modbusmq_input_t *
modbusmq_msg_input(modbusmq_context_t *context, modbusmq_msg_t *msg)
{
    modbusmq_config_t
        *config = context->config;

    if (!config)
    {
        return NULL;
    }

    int
        function = modbusmq_frame_function(context, &msg->frame[0]),
        address  = modbusmq_frame_addr(    context, &msg->frame[0]),
        slave    = modbusmq_frame_slave(   context, &msg->frame[0]);

    for(int i = 0; i < config->input_max; ++i)
    {
        modbusmq_input_t
            *input = &config->inputs[i];

        if (input->slave == slave    &&
            input->type  == function &&
            input->address + input->address_offset == address)
        {
            return input;
        }
    }

    return NULL;
}

/**
 * 
 * @brief Subscribe to a Modbusmq request at a fixed interval.
 * 
 * Creates a timer entry which periodically sends the given request and
 * processes the response. When a response is received, the registered
 * subscribe callback is invoked with the resulting message.
 * 
 * @param context: allocated context
 * @param msg: message template used for each periodic request
 * @param interval: interval between requests in milliseconds
 * 
 * @return 0 on success, < 0 on error
 */
int
modbusmq_subscribe(modbusmq_context_t *context, modbusmq_msg_t *msg, int interval)
{
    if (!context || !msg)
    {
        errno = EINVAL;
        return -1;
    }

    if (!context->config)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "modbusmq_subscribe: context->config not set — call modbusmq_set_config() first\n");
        errno = EINVAL;
        return -1;
    }

    int
        rounds = (context->config->query_mode == modbusmq_query_mode_rounds);

    // a round decides when a rounds-mode subscription is read, not interval
    if (!rounds)
    {
        assert(interval > 0 || interval == MODBUSMQ_INTERVAL_ONCE);
    }
    
    modbusmq_timer_t
        *timer = (modbusmq_timer_t *)malloc(sizeof(modbusmq_timer_t));
    if (!timer)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "Allocation error: %s\n", strerror(errno));
        assert(0);
        return -1;
    }
    memset(timer, 0, sizeof(modbusmq_timer_t));

    timer->timer_id        = modbusmq_timer_id();
    timer->timer_start     = millitime();
    timer->timer_interval  = interval;
    timer->orig_interval   = interval;
    timer->timer_next_time = timer->timer_start;

    if (interval == MODBUSMQ_INTERVAL_ONCE)
    {
        timer->is_once        = 1;
        timer->timer_interval = MODBUSMQ_ONCE_RETRY_MS;
        timer->orig_interval  = 0; // takes no share of a series cycle
    }

    memcpy(&timer->msg, msg, sizeof(modbusmq_msg_t));

    timer->slave = modbusmq_frame_slave(context, &msg->frame[0]);
    timer->tier  = modbusmq_tier_fast;

    if (rounds)
    {
        //
        // The tier lives on the input, so find the input this request reads:
        // the same slave, function and address match modbusmq_handle_msg()
        // uses to route the answer back. A request no input describes is
        // fast, so it is read every round rather than never.
        //
        modbusmq_input_t
            *input = modbusmq_msg_input(context, msg);

        if (input)
        {
            timer->tier = input->tier;
        }
    }

    if (!context->timer_head)
    {
        context->timer_head = timer;
    }
    else if (timer->is_once && !rounds)
    {
        // outside the parallel/series arithmetic below; first in line at start
        timer->next         = context->timer_head;
        context->timer_head = timer;
    }
    else if (rounds)
    {
        //
        // The round list is the config order: append. Rounds have no use for
        // the interval arithmetic below.
        //
        modbusmq_timer_t
            *tail = context->timer_head;

        while(tail->next)
        {
            tail = tail->next;
        }
        tail->next = timer;
    }
    else
    {
        modbusmq_timer_t
            *head = context->timer_head,
            *elem = head,
            *prev = elem;

        timer->timer_start = head->timer_start;
        
        // there are two timer-modes
        // 0: each timer is independent
        // 1: each timer executes after the other timer
        if (context->config->query_mode == modbusmq_query_mode_parallell)
        {
            timer->timer_next_time = timer->timer_start;

            if (timer->timer_interval < head->timer_interval)
            {
                timer->next = context->timer_head;
                context->timer_head = timer;
            }
            else
            {
                while(elem)
                {
                    if (timer->timer_interval < elem->timer_interval)
                    {
                        prev->next  = timer;
                        timer->next = elem;
                        break;
                    }
                    prev = elem;
                    elem = elem->next;
                }

                if (!prev->next)
                {
                    prev->next = timer;
                }
            }
        }
        else if (context->config->query_mode == modbusmq_query_mode_series)
        {
            // add previours timer->interval
            //
            // timer1: 1000ms
            // no change
            // add:
            // timer2: 1000ms
            //
            // timer1: start    0, interval 2000ms
            // timer2: start 1000, interval 2000ms (start = timer1.start[0] + timer2.orig_interval[1000]
            //
            // add
            // timer3: 3000ms
            // timer1: start    0, interval 5000ms 
            // timer2: start 1000, interval 5000ms (start = timer1.start[0] + timer2.orig_interval[1000])
            // timer3: start 4000, interval 5000ms (start = timer2.start[1000] + timer3.orig_interval[3000])
            //
            // add
            // timer4: 2000ms
            // timer1: next    0, interval 7000ms
            // timer2: next 1000, interval 7000ms
            // timer3: next 4000, interval 7000ms
            // timer4: next 6000, interval 7000ms
            
            millitime_t
                total_interval_ms = 0;

            // find tail
            while(elem)
            {
                // sum up all intervals for later use
                total_interval_ms += elem->orig_interval;

                // if (prev)
                // {
                //     // set new start-time
                //     elem->timer_next_time = prev->timer_start + elem->orig_interval;
                // }
                prev = elem;
                elem = elem->next;
            }

            // add new timer to the tail (prev is now tail)
            prev->next = timer;
            total_interval_ms += timer->orig_interval;

            // new start time
            timer->timer_next_time = prev->timer_next_time + timer->orig_interval;

            // now loop through the list and set the new calculated fixed interval
            elem = context->timer_head;
            while(elem)
            {
                if (!elem->is_once)
                {
                    elem->timer_interval = total_interval_ms;
                }
                elem = elem->next;
            }
            
        }
    }

    //    modbusmq_timer_debug_print(context);
    
    return 0;
}

/**
 * 
 * @brief Print the internal timer list for debugging.
 * 
 * Iterates over the context timer list and, when enabled, prints relative
 * timing and interval information for each active timer. Intended for
 * development-time inspection only.
 * 
 * @param context: allocated context
 * 
 * @return nothing
 */
void
modbusmq_timer_debug_print(modbusmq_context_t *context)
{
    assert(context);
    
    modbusmq_timer_t
        *head = context->timer_head,
        *elem = head;
    int
        nElem = 1;
    
    while(elem)
    {
        // a rounds-mode subscription has no interval of its own
        assert(elem->orig_interval > 0 || elem->is_once ||
               (context->config && context->config->query_mode == modbusmq_query_mode_rounds));

        if (0)
        {
            modbusmq_logf(MODBUSMQ_LOG_DEBUG, "timer%d.id=%d start=%d orig_interval=%d timer_interval=%d\n",
                   nElem,
                   elem->timer_id,
                   (int)(elem->timer_next_time - head->timer_next_time),
                   (int)elem->orig_interval,
                   (int)elem->timer_interval);
        }
        elem = elem->next;
    }
}


/**
 * 
 * @brief Determine whether a request or response frame is complete.
 * 
 * For writer frames this function checks that at least the minimum request
 * header length has been transmitted and that all bytes in the frame have
 * been written. For reader frames it returns how many additional bytes are
 * required to satisfy the minimum response header length, or 0 when the
 * frame is complete.
 * 
 * @param context: allocated context
 * @param frame: frame to inspect
 * 
 * @return 0 when the frame is complete
 *         > 0 when more data is required
 */

int
modbusmq_frame_incomplete(modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    int rc = 1;
    // printf("frame.is_req2 = %d\n", frame->is_req2);
    // printf("frame.is_writer = %d\n", frame->is_writer);
    // printf("frame.is_tcp = %d\n", frame->is_tcp);
    // printf("frame.length = %d\n", frame->length);
    // printf("frame.xmit = %d\n", frame->xmit);
    
    // if (frame->xmit < frame->length)
    // {
    //     rc = frame->length - frame->xmit;
    // }

    if (frame->is_writer)
    {
        if (frame->length >= context->req_header_min && frame->xmit == frame->length)
        {
            rc = 0;
        }
    }
    else // reader
    {
        if (frame->length == 0)
        {
            rc = context->res_header_min;
        }
        else if (frame->xmit < context->res_header_min)
        {
            rc = context->res_header_min - frame->xmit;

        }
        else if (frame->xmit == frame->length)
        {
            rc = 0;
        }
        // if (frame->xmit < context->res_header_min)
        // {
        //     rc = context->res_header_min - frame->xmit;
        // }
    }

    //printf("modbusmq_frame_incomplete = %d [%s]\n", rc, frame->is_writer ? "writer" : "reader");
    return rc;
}


/**
 * 
 * @brief Write a Modbusmq frame to the underlying transport.
 * 
 * Dispatches the write operation to either the Modbusmq TCP or Modbusmq RTU
 * backend depending on how the context was initialized. The frame is
 * written starting at frame->xmit and the field is updated with the number
 * of bytes successfully transmitted.
 * 
 * @param context: allocated context
 * @param fd: file descriptor or socket for the transport
 * @param frame: frame to write
 * 
 * @return > 0 number of bytes written in this call
 *         0  when the transport would block
 *        < 0 on write error
 */
int
modbusmq_write(modbusmq_context_t *context, int fd, modbusmq_frame_t *frame)
{
    int
        rc;
    assert(context);
    
    if (context->tcp)
    {
        rc = modbusmq_tcp_write(context, fd, frame);
    }
    else if (context->rtu)
    {
        rc = modbusmq_rtu_write(context, fd, frame);
    }
    else
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "modbusmq tcp/rtu context missing\n");
        assert(0);
        return -1;
    }

    return rc;
}

/**
 * 
 * @brief Read a Modbusmq frame from the underlying transport.
 * 
 * Dispatches the read operation to either the Modbusmq TCP or Modbusmq RTU
 * backend depending on the context configuration. The function appends
 * data to the frame buffer and updates frame->xmit.
 * 
 * @param context: allocated context
 * @param fd: file descriptor or socket for the transport
 * @param frame: frame to fill
 * 
 * @return > 0 number of bytes read in this call
 *         0  when the transport would block
 *        < 0 on read or framing error
 */
int
modbusmq_read(modbusmq_context_t *context, int fd, modbusmq_frame_t *frame)
{
    int
        rc;

    //fprintf(stderr, "modbusmq_read start\n");
    if (context->tcp)
    {
        rc = modbusmq_tcp_read(context, fd, frame);
    }
    else if (context->rtu)
    {
        rc = modbusmq_rtu_read(context, fd, frame);
    }
    else
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "modbusmq tcp/rtu context missing\n");
        assert(0);
        return -1;
    }


    // if (modbusmq_debug)
    // {
    //     fprintf(stderr, "modbusmq_read %d bytes\n", rc);
    //     assert(rc < 300);
    // }
    
    //fprintf(stderr, "modbusmq_read end\n");
    return rc;
}


/**
 *
 * @brief Size and validate a frame from its own bytes.
 *
 * Called when a response fails to match the request it was read for. Such a
 * frame is either a reply to a request already given up on, whose real answer
 * was merely late rather than lost, or genuine corruption — and the two are
 * told apart by asking whether the bytes form a complete, well-formed frame
 * on their own terms: the MBAP length field on tcp, the declared byte count
 * plus CRC on rtu. Neither transport needs to be told which requests are
 * outstanding to answer that.
 *
 * On a partial frame the reader's length is narrowed to the frame's own, so
 * the following reads stop on its boundary instead of on the boundary the
 * current request expected. The frame timeout remains the backstop for a
 * frame whose remainder never arrives.
 *
 * @param context: allocated context
 * @param frame: reader frame holding the unmatched bytes
 *
 * @return 1 when a whole valid frame has been read and can be discarded
 *         0 when more bytes are needed; frame->length sized to this frame
 *        < 0 when the bytes do not form a frame, so the stream is corrupt
 */
int
modbusmq_frame_drain(modbusmq_context_t *context, modbusmq_frame_t *frame)
{
    if (!context || !frame)
    {
        errno = EINVAL;
        return -1;
    }

    return context->cb.modbusmq_frame_drain(context, frame);
}

/**
 *
 * @brief Handle write/read processing for a single Modbusmq message.
 *
 * Given a message and a set of poll() revents, this function advances the
 * state of the associated request/response frames: it writes pending data,
 * reads response data when available, and invokes callbacks when a full
 * transaction completes or fails.
 * 
 * @param context: allocated context
 * @param msg: message being processed
 * @param revents: poll() events for the associated file descriptor
 * 
 * @return 0 on success or when more work remains
 *        < 0 on fatal error
 */

int
modbusmq_handle_write_read(modbusmq_context_t *context, modbusmq_msg_t *msg, int revents)
{
    int
        rc = 0;

    modbusmq_frame_t *writer = msg->frame[0].is_writer ? &msg->frame[0] : &msg->frame[1];
    modbusmq_frame_t *reader = msg->frame[1].is_writer == 0 ? &msg->frame[1] : &msg->frame[0];
        
    
    // Check if we need to write:
    if (modbusmq_frame_incomplete(context, writer))
    {
        //printf("need to write\n");
        if (revents & POLLOUT)
        {
            // a caller may poll POLLOUT on its own; the gap holds regardless
            if (writer->xmit == 0 && modbusmq_frame_delay_left(context, millitime()) > 0)
            {
                return 0;
            }

            //
            // About to put a fresh request on the wire: make sure nothing is
            // left over from a frame we gave up on, or its bytes become the
            // head of this request's response.
            //
            if (context->resync_pending && writer->xmit == 0)
            {
                modbusmq_resync(context);
            }

            context->last_write_ms = millitime();

            rc = modbusmq_write(context, context->fd, writer);
            if (rc < 0)
            {
                context->err++;
                modbusmq_logf(MODBUSMQ_LOG_ERROR, "Unable to write to socket: rc = %d\n", rc);
                return -1;
            }
            
            
            if (writer->length == writer->xmit)
            {
                if (modbusmq_debug >= 1)
                {
                    modbusmq_frame_debug(context, writer);
                }

                // a broadcast is done once it is on the wire: nobody answers
                if (modbusmq_msg_broadcast(context, msg))
                {
                    return 0;
                }

                memset(reader, 0, sizeof(*reader));
                reader->length = context->header_length;
                //printf("writer->length = %d, setting reader->length = %d\n", writer->length, reader->length);
            }
            else
            {
                ; //printf("writer->length = %d, writer->xmit = %d\n", writer->length, writer->xmit);
            }
            // printf("writer->length = %d, writer->xmit = %d\n", writer->length, writer->xmit);
            
        }
    }

    // Check if we need to read
    else if (modbusmq_frame_incomplete(context, reader))
    {
        //printf("need to read\n");
        if (revents & POLLIN)
        {
            context->last_read_ms = millitime();

            rc = modbusmq_read(context, context->fd, reader);

            if (rc < 0)
            {
                context->err++;
                modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s:%d:%s: Unable to read from socket: rc = %d, errno=%d, str=%s\n", __FILE__, __LINE__, __FUNCTION__, rc, errno, strerror(errno));
                return MODBUSMQ_ERR_TRANSPORT;
            }

            // Ensure what we have read matches what we requested
            if (modbusmq_check_header(context, msg) < 0)
            {
                //
                // A late reply to a request already given up on looks exactly
                // like this: a well-formed frame that identifies as someone
                // else's (wrong transaction id on tcp, wrong slave, function
                // or byte count on rtu). Ask the transport to size and check
                // the frame against its own bytes; one that holds up is a real
                // frame that simply is not ours, so step over exactly its own
                // bytes and keep waiting for the answer to this request.
                //
                // Flushing the whole receive buffer here instead is what turns
                // one late response into a permanent one-behind desync: at a
                // steady polling cadence this message's own real answer is
                // often already queued right behind the stale one, so the
                // flush discards it too and hands the backlog forward for
                // good.
                //
                //
                // ...unless it is an exception addressed to this very request,
                // which is not a stale frame at all: it is the answer, and the
                // answer is no. Stepping over it and waiting would burn the
                // whole frame timeout on a response that has already been and
                // gone, and then report the wrong reason for the failure.
                //
                // The reader is left exactly as it is, so the error callback
                // can still read the exception code off it.
                //
                if (context->cb.modbusmq_msg_exception(context, msg) > 0)
                {
                    return MODBUSMQ_ERR_EXCEPTION;
                }

                rc = modbusmq_frame_drain(context, reader);

                if (rc > 0)
                {
                    // stale frame stepped over; wait for this request's own answer
                    memset(reader, 0, sizeof(*reader));
                    reader->length = context->header_length;
                }

                if (rc >= 0)
                {
                    //
                    // Either the frame is stepped over, or only part of it has
                    // arrived and reader->length now describes that frame
                    // rather than the one we asked for, so the following reads
                    // stop on its boundary. Both leave a reader waiting on
                    // bytes, which the accounting at the end of this function
                    // reports as work still pending; the frame timeout in
                    // modbusmq_loop_prepare() covers a remainder that never
                    // comes.
                    //
                    rc = 0;

                    goto pending;
                }

                if (modbusmq_debug >= 1)
                {
                    modbusmq_frame_debug(context, reader);
                }

                //
                // The bytes do not form a frame at all, so the stream itself is
                // out of step and there is no boundary to step over. Drain to
                // silence and give up on this message.
                //
                context->err++;
                modbusmq_flush(context);
                context->resync_pending = 1;

                memset(reader, 0, sizeof(*reader));
                reader->length = context->header_length;

                return MODBUSMQ_ERR_PROTOCOL;
            }

            if (reader->xmit == reader->length)
            {
                rc = 0;

                if (modbusmq_debug >= 1)
                {
                    modbusmq_frame_debug(context, reader);
                }
            }
        }
    }
    else
    {
        // message is complete
        return 0;
    }

    if (rc != 0)
    {
        return rc;
    }

pending:

    // return number of bytes pending to write+read
    rc =
        writer->length - writer->xmit +
        reader->length - reader->xmit;

    //
    // 0 means "request written, response complete" to the caller, so never let
    // a reader that has not actually received a whole frame reach it that way
    // (a zero-length reader trivially satisfies length == xmit).
    //
    if (rc == 0 && (reader->length < context->res_header_min || reader->xmit != reader->length))
    {
        rc = context->res_header_min - reader->xmit;
        if (rc <= 0)
        {
            rc = 1;
        }
    }

    return rc;

}


/**
 *
 * @brief Drain the underlying transport receive buffer.
 *
 * For RTU this drains until the line has been silent for a full inter-frame
 * gap, so the stream is left aligned on a real frame boundary. Used to recover
 * from framing or protocol errors.
 *
 * @param context: allocated context
 *
 * @return number of bytes discarded, or < 0 on error
 */

int
modbusmq_flush(modbusmq_context_t *context)
{
    if (!context)
    {
        errno = EINVAL;
        return -1;
    }
    else if (context->tcp)
    {
        return modbusmq_tcp_flush(context);
    }
    else if (context->rtu)
    {
        return modbusmq_rtu_flush(context);
    }

    assert(0);
    return -1;
}

/**
 *
 * @brief Bring the receive stream back to a known-clean state.
 *
 * Called after a frame has been discarded, and again before the next request
 * goes out. The two calls do different jobs: the first swallows whatever is
 * still arriving right now, the second catches a reply that only showed up
 * after we had already given up on it. Without the second one a late response
 * is still sitting in the buffer when the next request is sent, and gets read
 * as that request's answer — every following response then belongs to the
 * previous request, permanently, which maps every value onto the wrong topic.
 *
 * @param context: allocated context
 *
 * @return nothing
 */
void
modbusmq_resync(modbusmq_context_t *context)
{
    if (!context)
    {
        errno = EINVAL;
        return;
    }

    context->resync_pending = 0;
    modbusmq_flush(context);
}

/**
 * 
 * @brief Process a single queued Modbusmq message wrapper.
 * 
 * Performs write/read handling for the wrapped message and, if the message
 * represents a subscription, may reschedule the timer for the next
 * request. For normal (non-subscription) messages it may dequeue and free
 * the wrapper when the transaction is complete.
 * 
 * @param context: allocated context
 * @param wrapper: message wrapper from the internal queue
 * 
 * @return 0 on success or when more work remains
 *        < 0 on fatal error
 */
int
modbusmq_handle_msg(modbusmq_context_t *context, modbusmq_msg_wrapper_t *wrapper)
{
    // modbusmq_logf(MODBUSMQ_LOG_INFO, "modbusmq_handle_msg\n");
    // written request complete
    // read    response complete
    // call user function
    // deallocate element
    //
    int
        rc = modbusmq_check(context, &wrapper->msg);

    //
    // Only a fully received, CRC-verified frame may be decoded. rc > 0 means
    // the frame is still short: its buffer tail is whatever was there before,
    // and publishing that produces channels that read as clean zeros. rc < 0
    // means it was rejected outright. Either way, drop the message — leaving it
    // queued would stall this subscription until the frame timeout evicts it.
    //
    if (rc != 0)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s discarding response: %s (rc=%d). action: discard frame and resync\n",
                      modbusmq_msg_tag(context, &wrapper->msg),
                      rc < 0 ? "failed validation" : "incomplete frame",
                      rc);

        context->err++;

        // drain what is on the wire now, and again before the next request in
        // case the frame we gave up on is still on its way
        modbusmq_flush(context);
        context->resync_pending = 1;

        modbusmq_report_error(context, &wrapper->msg, modbusmq_reject_reason(context, &wrapper->msg));

        context->msg_wrapper_head = context->msg_wrapper_head->next;
        free(wrapper);

        return MODBUSMQ_ERR_PROTOCOL;
    }

    if (wrapper->flags == MODBUSMQ_MSG_POST && modbusmq_raw_pending(context, &wrapper->msg))
    {
        modbusmq_raw_done(context, &wrapper->msg);
    }
    else if (wrapper->flags == MODBUSMQ_MSG_POST)
    {
        // callback to user
        if (context->message_cb)
        {
            context->message_cb(context, &wrapper->msg);
        }
    }
    else if (wrapper->flags == MODBUSMQ_MSG_SUBSCRIBE && context->subscribe_cb)
    {
        modbusmq_config_t
            *modbusmq_config = modbusmq_config_get();

        modbusmq_slave_update(context, wrapper->msg.msg_id, 1);

        // a valid reply ends a once read until the next reset
        modbusmq_timer_t
            *timer = modbusmq_timer_find(context, wrapper->msg.msg_id);
        if (timer && timer->is_once)
        {
            timer->timer_next_time = UINT64_MAX;
        }

        //
        // Find the input block this response answers. Slave and address alone
        // do not identify it: coils, discrete inputs, holding and input
        // registers are four separate address spaces on the wire, so a status
        // block at input_register 0x0000 and an alarm block at discrete_input
        // 0x0000 are both legitimate and both match on address. Matching on
        // the function code too keeps a 5-byte bit response from being decoded
        // against a 31-register channel table, and register bytes from being
        // published as alarm bits. modbusmq_input_t.type is the read function
        // code, so it compares directly.
        //
        // Everything is taken from the request frame: it is what we sent, and
        // it is the one the address_offset was applied to.
        //
        int
            function = modbusmq_frame_function(context, &wrapper->msg.frame[0]),
            address  = modbusmq_frame_addr(    context, &wrapper->msg.frame[0]),
            slave    = modbusmq_frame_slave(   context, &wrapper->msg.frame[0]),
            matched  = 0;

        for(int i = 0; i < modbusmq_config->input_max; ++i)
        {
            modbusmq_input_t
                *input = &modbusmq_config->inputs[i];

            if (input->slave != slave     ||
                input->type  != function  ||
                input->address + input->address_offset != address)
            {
                continue;
            }

            context->subscribe_cb(context, &wrapper->msg, input);
            matched++;
        }

        if (matched == 0)
        {
            modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s response matches no input block (function %d). action: dropped\n",
                          modbusmq_msg_tag(context, &wrapper->msg), function);
        }
    }
                
    // clean up
    context->msg_wrapper_head = context->msg_wrapper_head->next;
    free(wrapper);
    wrapper = NULL;

    return 0;
}

/**
 *
 * @brief Whether the current round still has a poll on the queue.
 *
 * A round's polls are subscriptions, and one-shot posts never are, so a
 * write the application posts mid-round neither holds the round open nor
 * counts as part of it.
 *
 * @param context: allocated context
 *
 * @return 1 while a subscription is queued or in flight, 0 otherwise
 */
static int
modbusmq_round_busy(modbusmq_context_t *context)
{
    modbusmq_msg_wrapper_t
        *wrapper = context->msg_wrapper_head;

    while(wrapper)
    {
        if (wrapper->flags == MODBUSMQ_MSG_SUBSCRIBE)
        {
            return 1;
        }
        wrapper = wrapper->next;
    }

    return 0;
}

/**
 *
 * @brief The slave whose deep inputs the next round reads.
 *
 * The slaves that have deep inputs, ordered by first appearance in the round
 * list (the config order), visited round-robin: the one after the slave the
 * last round read, wrapping, or the first one when no round has read any.
 *
 * @param context: allocated context
 *
 * @return a slave, or -1 when no input is deep
 */
static int
modbusmq_round_next_deep_slave(modbusmq_context_t *context)
{
    uint8_t
        order[256],
        seen[256];
    int
        norder = 0;

    memset(seen, 0, sizeof(seen));

    for(modbusmq_timer_t *elem = context->timer_head; elem; elem = elem->next)
    {
        if (elem->tier != modbusmq_tier_deep || elem->slave < 0 || elem->slave > 255 || seen[elem->slave])
        {
            continue;
        }
        // an unresponsive slave only gets the deep turn when its probe is due
        if (elem->unresponsive && millitime() < elem->retry_at)
        {
            continue;
        }
        seen[elem->slave] = 1;
        order[norder++]   = elem->slave;
    }

    if (norder == 0)
    {
        return -1;
    }

    for(int i = 0; i < norder; ++i)
    {
        if (order[i] == context->round_deep_slave)
        {
            return order[(i + 1) % norder];
        }
    }

    return order[0];
}

/**
 *
 * @brief Queue the subscriptions of one tier, optionally of one slave only.
 *
 * @param context: allocated context
 * @param tier: modbusmq_tier_fast or modbusmq_tier_deep
 * @param slave: only this slave's, or -1 for every slave
 *
 * @return nothing
 */
static void
modbusmq_round_post(modbusmq_context_t *context, int tier, int slave)
{
    for(modbusmq_timer_t *elem = context->timer_head; elem; elem = elem->next)
    {
        if (elem->tier != tier || (slave >= 0 && elem->slave != slave))
        {
            continue;
        }
        if (elem->is_once && elem->timer_next_time == UINT64_MAX)
        {
            continue; // answered since the last reset
        }
        if (!modbusmq_slave_gate(context, elem, millitime()))
        {
            continue;
        }

        elem->msg.msg_id = elem->timer_id;
        modbusmq_post_internal(context, &elem->msg, MODBUSMQ_MSG_SUBSCRIBE);
    }
}

/**
 *
 * @brief The rounds-mode counterpart of the timer walk below.
 *
 * A round is posted onto the queue in one go: every fast input, then the
 * deep inputs of the next slave in round-robin order, then the deep inputs of
 * the focus slave when that is another one. The queue already sends one
 * request at a time, from its head, and already lets a one-shot post jump
 * ahead of queued polls, so a round needs neither of those built again.
 *
 * The round has completed when none of its polls is left on the queue,
 * whether each one was answered, timed out or failed. The next one starts
 * then, or once input.round_interval has passed since this one started,
 * whichever is later.
 *
 * @param context: allocated context
 * @param sleep_time: in/out, lowered to when the next round is due
 *
 * @return 0
 */
static int
modbusmq_loop_prepare_rounds(modbusmq_context_t *context, millitime_t *sleep_time)
{
    millitime_t
        millisleep = (*sleep_time > 0) ? *sleep_time : 1000,
        time_now   = millitime();

    if (context->round_active && !modbusmq_round_busy(context))
    {
        context->round_active  = 0;
        context->round_last_ms = time_now - context->round_start_ms;
    }

    if (!context->round_active && context->timer_head)
    {
        millitime_t
            due = context->round_start_ms + (millitime_t)context->config->round_interval_ms;

        if (time_now >= due)
        {
            int
                deep_slave = modbusmq_round_next_deep_slave(context);

            context->round_active   = 1;
            context->round_start_ms = time_now;
            context->round_count++;

            modbusmq_round_post(context, modbusmq_tier_fast, -1);

            if (deep_slave >= 0)
            {
                modbusmq_round_post(context, modbusmq_tier_deep, deep_slave);
                context->round_deep_slave = deep_slave;
            }

            if (context->round_focus >= 0 && context->round_focus != deep_slave)
            {
                modbusmq_round_post(context, modbusmq_tier_deep, context->round_focus);
            }
        }
        else
        {
            millisleep = MODBUSMQ_MIN(millisleep, due - time_now);
        }
    }

    *sleep_time = millisleep;
    return 0;
}

/**
 *
 * @brief Read every round the deep inputs of one slave as well.
 *
 * @param context: allocated context, query_mode rounds
 * @param slave: the slave, or -1 for none
 *
 * @return 0 on success, < 0 when not in rounds mode or no deep input has
 *         that slave
 */
int
modbusmq_set_focus(modbusmq_context_t *context, int slave)
{
    if (!context || !context->config || context->config->query_mode != modbusmq_query_mode_rounds)
    {
        errno = EINVAL;
        return -1;
    }

    if (slave == -1)
    {
        context->round_focus = -1;
        return 0;
    }

    for(modbusmq_timer_t *elem = context->timer_head; elem; elem = elem->next)
    {
        if (elem->tier == modbusmq_tier_deep && elem->slave == slave)
        {
            context->round_focus = slave;
            return 0;
        }
    }

    errno = ENOENT;
    return -1;
}

/**
 *
 * @brief The slave id of a module, for modbusmq_set_focus().
 *
 * A UI knows a module by the id its topics carry (%i: module.id, or the index
 * 0..module.count-1); the bus by its slave (module.slave, or module.slave_first
 * + index). This is the one place that maps the first onto the second.
 *
 * @param context: allocated context, with a config set
 * @param id: the module id as the topics print it
 *
 * @return the slave, or < 0 when module templates are off or no module has id
 */
int
modbusmq_module_slave(modbusmq_context_t *context, int id)
{
    if (!context || !context->config)
    {
        errno = EINVAL;
        return -1;
    }

    const modbusmq_config_t
        *config = context->config;

    for(int m = 0; m < config->module_count; ++m)
    {
        if ((config->module_ids ? config->module_ids[m] : m) != id)
        {
            continue;
        }
        return config->module_slaves ? config->module_slaves[m] : config->module_slave_first + m;
    }

    errno = ERANGE;
    return -1;
}

/**
 *
 * @brief The focus slave set by modbusmq_set_focus().
 *
 * @param context: allocated context
 *
 * @return the slave, or -1 for none
 */
int
modbusmq_get_focus(modbusmq_context_t *context)
{
    if (!context)
    {
        errno = EINVAL;
        return -1;
    }

    return context->round_focus;
}

/**
 *
 * @brief Round counters, for a status page.
 *
 * @param context: allocated context
 * @param round_count: out, rounds started since the context was created; may be NULL
 * @param last_round_ms: out, duration of the last completed round; may be NULL
 *
 * @return 0 on success, < 0 on bad arguments
 */
int
modbusmq_round_stats(modbusmq_context_t *context, uint32_t *round_count, int *last_round_ms)
{
    if (!context)
    {
        errno = EINVAL;
        return -1;
    }

    if (round_count)
    {
        *round_count = context->round_count;
    }

    if (last_round_ms)
    {
        *last_round_ms = (int)context->round_last_ms;
    }

    return 0;
}

/**
 *
 * @brief Start time of the current or last round, on the millitime() clock.
 *
 * @param context: allocated context
 * @param start_ms: out, millitime() when the round started; 0 before the first round
 *
 * @return 0 on success, < 0 on bad arguments
 */
int
modbusmq_round_start(modbusmq_context_t *context, millitime_t *start_ms)
{
    if (!context || !start_ms)
    {
        errno = EINVAL;
        return -1;
    }

    *start_ms = context->round_start_ms;
    return 0;
}

/**
 * 
 * @brief Prepare poll() events for active Modbusmq subscriptions.
 * 
 * Walks all active subscription timers, schedules due requests, and updates
 * the caller-provided sleep_time and poll_events with the next timeout and
 * the appropriate POLLIN/POLLOUT mask for the Modbusmq file descriptor.
 * 
 * @param context: allocated context
 * @param sleep_time: in/out pointer to the minimum sleep time in milliseconds
 * @param poll_events: in/out pointer to poll event mask for Modbusmq fd
 * 
 * @return 0 on success, < 0 on error
 */

int
modbusmq_loop_prepare_subscription(modbusmq_context_t *context, millitime_t *sleep_time, int16_t *poll_events)
{
    (void)poll_events;
    //
    // sleep_time is in/out: the caller's value is the ceiling, and the next due
    // subscription only ever lowers it. 0 means "no ceiling of my own", and
    // gets the 1000 ms default. A caller with its own timer due sooner passes
    // that instead and gets it back untouched when no subscription beats it.
    //
    if (context->config && context->config->query_mode == modbusmq_query_mode_rounds)
    {
        return modbusmq_loop_prepare_rounds(context, sleep_time);
    }

    millitime_t millisleep = (*sleep_time > 0) ? *sleep_time : 1000;

    //    modbusmq_timer_debug_print(context);
    
    //
    // foreach timer (sorted by minimal delay first)
    // find out if our timer has been reach and call function
    // calculate new time
    //
    // calculate minimal sleep time
    if (context->timer_head)
    {
        millitime_t
            time_now = millitime();
        modbusmq_timer_t
            *elem = context->timer_head;
        
        while(elem)
        {
            if (elem->timer_next_time <= time_now)
            {
                // ensure there are no other subscriptions active for this timer
                modbusmq_msg_wrapper_t
                    *w1 = context->msg_wrapper_head;
                while(w1)
                {
                    if (w1->msg.msg_id == elem->timer_id)
                    {
                        break;
                    }
                    w1 = w1->next;
                }

                // only add new subscription if there are no subscriptions for this timer_id
                if (!w1 || w1->msg.msg_id != elem->timer_id)
                {
                    if (modbusmq_slave_gate(context, elem, time_now))
                    {
                        elem->msg.msg_id = elem->timer_id;
                        modbusmq_post_internal(context, &elem->msg, MODBUSMQ_MSG_SUBSCRIBE);
                    }
                    elem->timer_next_time += elem->timer_interval;
                }
                
            }

            millisleep = MODBUSMQ_MIN(millisleep, elem->timer_next_time - time_now);
            elem = elem->next;
        }
    }

    *sleep_time = millisleep;
    return 0;
}


/**
 * 
 * @brief Prepare the main Modbusmq loop poll() parameters.
 * 
 * Computes the appropriate sleep time and event mask for the Modbusmq
 * connection based on the state of queued messages and subscription
 * timers. This is typically called before blocking in poll().
 * 
 * @param context: allocated context
 * @param sleep_time: out parameter with maximum time to sleep in milliseconds
 * @param events: out parameter with POLLIN/POLLOUT mask for Modbusmq fd;
 *                overwritten, so the caller adds its own bits after the call
 *
 * @return the descriptor to poll, or -1 when there is no connection
 */

int
modbusmq_loop_prepare(modbusmq_context_t *context, millitime_t *sleep_time, int16_t *events)
{
    if (!context)
    {
        errno = EINVAL;
        return -1;
    }

    // out parameter: the code below only ORs bits in
    *events = 0;

    if (context->fd < 0)
    {
        return -1;
    }

    
    //
    // first check if current msg is handled properly
    //
    modbusmq_msg_wrapper_t
        *wrapper = context->msg_wrapper_head;
    if (wrapper)
    {
        millitime_t
            time_now = millitime();

        if (wrapper->head_since_ms == 0)
        {
            wrapper->head_since_ms = time_now;
        }

        modbusmq_frame_t
            *head_writer = wrapper->msg.frame[0].is_writer ? &wrapper->msg.frame[0] : &wrapper->msg.frame[1];

        //
        // last_write_ms only means anything once this request is actually on
        // the wire. A message that is still queued behind the previous one
        // would otherwise be timed out against a write it never made — with a
        // poll interval longer than frame_timeout that discards requests before
        // they are ever sent.
        //
        int
            request_sent = (head_writer->length > 0 && head_writer->xmit == head_writer->length);

        if (request_sent && (time_now - context->last_write_ms) >= context->frame_timeout_ms)
        {
            // discard this packages
            modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s no response within %llu ms. action: discard request and continue\n",
                          modbusmq_msg_tag(context, &wrapper->msg),
                          (unsigned long long)context->frame_timeout_ms);

            modbusmq_report_error(context, &wrapper->msg, MODBUSMQ_ERR_TIMEOUT);

            if (modbusmq_debug)
            {
                // modbusmq_logf(MODBUSMQ_LOG_ERROR, "res.res_length = %d\nres.res_received = %d\n", wrapper->msg.res_length, wrapper->msg.res_xmit);
                modbusmq_logf(MODBUSMQ_LOG_ERROR, "time_diff_ms = %llu\n", (unsigned long long)(time_now - context->last_write_ms));
            }
            
            if (modbusmq_debug)
            {
                modbusmq_frame_debug(context, &wrapper->msg.frame[0]);
                modbusmq_frame_debug(context, &wrapper->msg.frame[1]);
            }

            context->msg_wrapper_head = context->msg_wrapper_head->next;
            free(wrapper);
            wrapper = NULL;

            // have already sent request, but received no response
            context->err++;
            context->tx++;

            context->last_write_ms = 0;
            context->last_read_ms  = time_now; // a late answer may still be on the bus: gap from here

            //
            // The response may simply be late rather than lost. Drain now, and
            // again before the next request goes out — otherwise it arrives
            // into an empty buffer and gets read as the answer to whichever
            // request follows, shifting request/response pairing by one for
            // good. Every frame then still passes slave, function and CRC
            // checks while carrying another block's registers.
            //
            // A late frame that slips past both drains is caught on arrival
            // instead: it fails the header check against whichever request is
            // then outstanding, and modbusmq_frame_drain() steps over it
            // without disturbing that request.
            //
            modbusmq_flush(context);
            context->resync_pending = 1;
        }
        else if (!request_sent && (time_now - wrapper->head_since_ms) >= context->frame_timeout_ms)
        {
            //
            // The clock here runs from when this wrapper became head of the
            // queue, not from when it was posted. In parallel query mode a
            // request sits behind others until it is its turn; timing it
            // from post would discard it the moment it reached the head on
            // a slow RTU link, before it ever had a chance to go out.
            //
            modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s not sent within %llu ms, the link never became writable. action: discard request and continue\n",
                          modbusmq_msg_tag(context, &wrapper->msg),
                          (unsigned long long)context->frame_timeout_ms);

            modbusmq_report_error(context, &wrapper->msg, MODBUSMQ_ERR_TIMEOUT);

            context->msg_wrapper_head = context->msg_wrapper_head->next;
            free(wrapper);
            wrapper = NULL;

            context->err++;
            context->last_write_ms = 0;

            modbusmq_flush(context);
            context->resync_pending = 1;
        }
    }

    modbusmq_loop_prepare_subscription(context, sleep_time, events);
    
    wrapper = context->msg_wrapper_head;
    if (!wrapper)
    {
        // queue empty, but the connection is still live — the caller polls
        // the fd anyway so it notices POLLERR/POLLHUP.
        return context->fd;
    }

    modbusmq_frame_t
        *writer = &wrapper->msg.frame[0],
        *reader = &wrapper->msg.frame[1];

    if (!wrapper->msg.frame[0].is_writer)
    {
        writer = &wrapper->msg.frame[1];
        reader = &wrapper->msg.frame[0];
    }
    writer->is_writer = 1;
    reader->is_writer = 0;
    
    
    // must write request first
    if (modbusmq_frame_incomplete(context, writer))
    {
        if (writer->xmit == 0)
        {
            millitime_t
                delay_left = modbusmq_frame_delay_left(context, millitime());

            // still in the quiet gap: sleep it out instead of asking for POLLOUT
            if (delay_left > 0)
            {
                if (delay_left < *sleep_time)
                {
                    *sleep_time = delay_left;
                }
                return context->fd;
            }
        }
        *events |= POLLOUT;
        return context->fd;
    }
    else if (modbusmq_frame_incomplete(context, reader))
    {
        // sometimes the device will give a shorter answer compared to requested
        // e.g. you ask for 22 values, but only get 8 values in return.
        // check and adjust the expected res_length

        *events |= POLLIN;

        return context->fd;
    }

    // neither frame needs write nor read right now, but the connection is
    // still live — the caller polls the fd anyway so it notices
    // POLLERR/POLLHUP.
    return context->fd;
}


/**
 * 
 * @brief Send a Modbusmq message and optionally wait for completion.
 * 
 * Enqueues the message for processing and, if mswait is > 0, blocks in a
 * loop calling poll() and modbusmq_loop_write_read() until the transaction
 * completes or the timeout expires.
 * 
 * @param context: allocated context
 * @param msg: message to send
 * @param mswait: maximum time to wait in milliseconds. 0 is non-blocking, and
 *                a negative value is treated as 0 rather than compared against
 *                an unsigned elapsed time, which would have waited forever.
 *
 * @return 0 when a complete, validated response was received
 *         > 0 when the wait expired without one
 *         < 0 on error (MODBUSMQ_ERR_TRANSPORT / MODBUSMQ_ERR_PROTOCOL)
 */

int
modbusmq_send(modbusmq_context_t *context, modbusmq_msg_t *msg, int mswait)
{

    if (!context || !msg)
    {
        errno = EINVAL;
        return -1;
    }

    modbusmq_frame_t *writer =  msg->frame[0].is_writer ? &msg->frame[0] : &msg->frame[1];
    modbusmq_frame_t *reader = (!msg->frame[0].is_writer) ? &msg->frame[0] : &msg->frame[1];

    assert(writer != reader);

    msg->req_id = modbusmq_next_req_id(context);

    struct pollfd pollfds[10];

    //
    // Clamped and widened once here: the loop below compares this against an
    // unsigned elapsed time, so a negative mswait would otherwise convert to a
    // huge positive wait.
    //
    millitime_t
        wait_ms = (mswait > 0) ? (millitime_t)mswait : 0;

    millitime_t
        start_time_ms = millitime(),
        time_now      = start_time_ms;


    modbusmq_msg_prepare(context, msg);

    int
        result = 1; // no complete response yet

    do
    {
        time_now = millitime();

        int
            nfds = 0;
            
        millitime_t
            millisleep = 100; 

        memset(pollfds, 0, sizeof(pollfds));

        pollfds[0].fd = context->fd;
        pollfds[0].events |= POLLERR | POLLHUP;
        
        
        millitime_t
            delay_left = 0;

        if (modbusmq_frame_incomplete(context, writer))
        {
            if (writer->xmit == 0)
            {
                delay_left = modbusmq_frame_delay_left(context, time_now);
            }
            if (delay_left > 0)
            {
                millisleep = MODBUSMQ_MIN(millisleep, delay_left);
            }
            else
            {
                pollfds[0].events |= POLLOUT;
            }
        }
        else if (modbusmq_frame_incomplete(context, reader))
        {
            pollfds[0].events |= POLLIN;
        }

        nfds++;

        int rc = poll(pollfds, nfds, millisleep);

        if (rc < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            modbusmq_logf(MODBUSMQ_LOG_ERROR, "poll failed: rc = %d, errno=%d, str=%s\n", rc, errno, strerror(errno));
            result = MODBUSMQ_ERR_TRANSPORT;
            break;
        }
        else if (rc == 0)
        {
            // normal timeout
        }
        else
        {
            if (pollfds[0].revents & (POLLIN | POLLOUT))
            {
                // if (pollfds[0].revents & POLLIN)
                //     printf("pollfds[0] POLLIN\n");
                // if (pollfds[0].revents & POLLOUT)
                //     printf("pollfds[0] POLLOUT\n");
                //
                // modbusmq
                //
                rc = modbusmq_handle_write_read(context, msg, pollfds[0].revents);
                if (rc == MODBUSMQ_ERR_PROTOCOL)
                {
                    //
                    // A frame was rejected and the stream resynced. The reader
                    // has been rearmed, so keep waiting out the remaining time
                    // in case the real answer is still coming, but remember the
                    // failure in case it never does.
                    //
                    modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s frame rejected, stream resynced. action: keep waiting for the real response\n",
                                  modbusmq_msg_tag(context, msg));
                    modbusmq_report_error(context, msg, modbusmq_reject_reason(context, msg));
                    result = MODBUSMQ_ERR_PROTOCOL;
                }
                else if (rc == MODBUSMQ_ERR_EXCEPTION)
                {
                    //
                    // The answer is in and it is a refusal, so there is
                    // nothing left to wait for.
                    //
                    int
                        code = modbusmq_frame_exception_code(context, reader);

                    modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s device refused the request: %s (%d). action: give up\n",
                                  modbusmq_msg_tag(context, msg), modbusmq_exception_string(code), code);

                    modbusmq_report_error(context, msg, MODBUSMQ_ERR_EXCEPTION);
                    result = MODBUSMQ_ERR_PROTOCOL;
                    break;
                }
                else if (rc < 0)
                {
                    modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s transport error rc=%d, err=%s. action: give up\n",
                                  modbusmq_msg_tag(context, msg), rc, strerror(errno));
                    modbusmq_report_error(context, msg, MODBUSMQ_ERR_TRANSPORT);
                    result = MODBUSMQ_ERR_TRANSPORT;
                    break;
                }
                else if (rc == 0)
                {
                    //
                    // Frame is complete — validate it before reporting success,
                    // so a caller that only checks the return value never
                    // decodes an unverified response.
                    //
                    result = modbusmq_check(context, msg);
                    if (result != 0)
                    {
                        modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s response failed validation (rc=%d). action: discard frame and resync\n",
                                      modbusmq_msg_tag(context, msg), result);
                        modbusmq_flush(context);
                        context->resync_pending = 1;
                        modbusmq_report_error(context, msg, modbusmq_reject_reason(context, msg));
                        result = MODBUSMQ_ERR_PROTOCOL;
                    }
                    break;
                }

            }
        }
    } while ((time_now - start_time_ms) < wait_ms);

    if (result > 0)
    {
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s no complete response within %d ms. action: give up\n",
                      modbusmq_msg_tag(context, msg), mswait);
        modbusmq_report_error(context, msg, MODBUSMQ_ERR_TIMEOUT);
    }

    return result;
}

/**
 * 
 * @brief One iteration of the Modbusmq event loop write/read handling.
 * 
 * Called after poll() returns to process the poll revents for the Modbusmq
 * file descriptor. It delegates to modbusmq_handle_write_read() for the
 * head of the message queue and advances message state accordingly.
 * 
 * @param context: allocated context
 * @param revents: poll() revents for the Modbusmq file descriptor
 * 
 * @return 0 on success or when more work remains
 *        < 0 on fatal error
 */

int
modbusmq_loop_write_read(modbusmq_context_t *context, int revents)
{
    if (!context)
    {
        errno = EINVAL;
        return -1;
    }

    modbusmq_msg_wrapper_t
        *wrapper = context->msg_wrapper_head;
    if (!wrapper)
    {
        //
        // Nothing queued, but the caller polls the descriptor even when idle so
        // a link that drops between requests is noticed now rather than when
        // the next timer fires and finds it dead.
        //
        if (revents & (POLLERR | POLLHUP))
        {
            context->err++;
            modbusmq_logf(MODBUSMQ_LOG_ERROR, "connection closed while idle (revents=0x%x)\n", revents);
            return MODBUSMQ_ERR_TRANSPORT;
        }

        return 0;
    }
    
    int
        rc = modbusmq_handle_write_read(context, &wrapper->msg, revents);

    if (rc == 0)
    {
        // One message is complete: request + response
        context->tx++;
        context->rx++;
        rc = modbusmq_handle_msg(context, wrapper);
    }
    else if (rc == MODBUSMQ_ERR_EXCEPTION)
    {
        //
        // The device answered and the answer was no. The request is finished,
        // so drop it and let the queue move on -- but nothing is wrong with
        // the stream and there is nothing to resync: a complete, correctly
        // addressed frame was read, it just carried a refusal.
        //
        int
            code = modbusmq_frame_exception_code(context, &wrapper->msg.frame[1]);

        modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s device refused the request: %s (%d). action: discard request and continue\n",
                      modbusmq_msg_tag(context, &wrapper->msg), modbusmq_exception_string(code), code);

        context->err++;
        modbusmq_report_error(context, &wrapper->msg, MODBUSMQ_ERR_EXCEPTION);

        context->msg_wrapper_head = wrapper->next;
        free(wrapper);

        //
        // Reported upward as a rejected frame all the same. What a caller has
        // to do about the stream is identical, and handing an existing caller
        // a code it has never seen would have it read this as something worse
        // than a device declining one register.
        //
        rc = MODBUSMQ_ERR_PROTOCOL;
    }
    else if (rc == MODBUSMQ_ERR_PROTOCOL)
    {
        //
        // The frame was rejected and the stream has been resynced, but this
        // message is now unanswerable: drop it so the queue moves on to the
        // next request instead of stalling until the frame timeout.
        //
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s response rejected. action: discard request and continue\n",
                      modbusmq_msg_tag(context, &wrapper->msg));

        modbusmq_report_error(context, &wrapper->msg, modbusmq_reject_reason(context, &wrapper->msg));

        context->msg_wrapper_head = wrapper->next;
        free(wrapper);
    }
    else if (rc < 0)
    {
        context->err++;
        modbusmq_logf(MODBUSMQ_LOG_ERROR, "%s transport error rc=%d, err=%s\n",
                      modbusmq_msg_tag(context, &wrapper->msg), rc, strerror(errno));
        modbusmq_report_error(context, &wrapper->msg, MODBUSMQ_ERR_TRANSPORT);

        //
        // The request is dead either way once the transport has failed.
        // Unlink and free it here so a caller that does not call
        // modbusmq_reset_queue() isn't left blocked behind it, and so it
        // doesn't get the same failure reported again on every subsequent
        // poll.
        //
        context->msg_wrapper_head = wrapper->next;
        free(wrapper);
    }
    else if (rc > 0)
    {
        // modbusmq_logf(MODBUSMQ_LOG_INFO, "%s:%d:%s: msg.req=[%d:%d] msg.res=[%d:%d] revents=%s | %s\n", __FILE__, __LINE__, __FUNCTION__,
        //             wrapper->msg.frame[index].xmit, wrapper->msg.req_length,
        //             wrapper->msg.res_xmit, wrapper->msg.res_length,
        //             (revents & POLLIN) ? "POLLIN" : "",
        //             (revents & POLLOUT) ? "POLLOUT" : ""
        // );
        // still data to be read/written
    }
    
    return rc;
}
