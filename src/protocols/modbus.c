// Modbus TCP / RTU master. Once per period, inputs are written to holding
// registers or coils, and outputs are read from any of the four data areas.
// Neighbouring addresses share one request.

#include "../json.h"
#include "../log.h"
#include "../protocol.h"

#include <modbus.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum
{
    AREA_HOLDING,
    AREA_COIL,
    AREA_INPUT_REGISTER, // read-only
    AREA_DISCRETE_INPUT, // read-only
    AREA_COUNT
} area_t;

static const struct
{
    const char *name;  // value of "area" in the config
    const char *label; // for messages
    bool bits;         // single bits instead of 16-bit registers
    bool read_only;
} area_info[AREA_COUNT] = {
    [AREA_HOLDING]        = {"holding",        "holding register", false, false},
    [AREA_COIL]           = {"coil",           "coil",             true,  false},
    [AREA_INPUT_REGISTER] = {"input_register", "input register",   false, true},
    [AREA_DISCRETE_INPUT] = {"discrete_input", "discrete input",   true,  true},
};

typedef struct
{
    var_t *var;
    area_t area;
    uint16_t address;
    uint16_t count; // registers used by the type, or 1 bit

    value_t value;    // inputs: value to send in this cycle
    bool ready;       // inputs: has a value
    bool failing;     // refused by the device: requested on its own until it works
    bool alone;       // the device can't handle it in a group: always on its own
    size_t proven;    // length of the last group starting here that worked
} reg_t;

typedef struct
{
    const char *conn;
    modbus_t *ctx;
    bool little_words; // word order for multi-register values
    reg_t *regs;       // inputs (config order), then outputs (address order)
    size_t input_count, count;
} modbus_conn_t;

static uint16_t reg_count(type_t type)
{
    return type_size(type) <= 2 ? 1 : (uint16_t)(type_size(type) / 2);
}

// --- value <-> registers -----------------------------------------------------

static void encode(const modbus_conn_t *m, const reg_t *r, uint16_t *regs)
{
    type_t type = var_type(r->var);
    value_t v = r->value;

    switch (type)
    {
        case TYPE_BOOL:  regs[0] = v.b ? 1 : 0; return;
        case TYPE_UINT8: regs[0] = v.u8; return;
        case TYPE_INT8:  regs[0] = (uint16_t)(int16_t)v.i8; return; // sign-extended
        default: break;
    }

    uint8_t bytes[8];
    value_to_be(type, v, bytes);
    for (uint16_t i = 0; i < r->count; i++)
    {
        uint16_t word = (uint16_t)(bytes[2 * i] << 8 | bytes[2 * i + 1]);
        regs[m->little_words ? r->count - 1 - i : i] = word;
    }
}

static value_t decode(const modbus_conn_t *m, const reg_t *r, const uint16_t *regs)
{
    type_t type = var_type(r->var);
    value_t v = {0};

    switch (type)
    {
        case TYPE_BOOL:  v.b = regs[0] != 0; return v;
        case TYPE_UINT8: v.u8 = (uint8_t)regs[0]; return v;
        case TYPE_INT8:  v.i8 = (int8_t)(uint8_t)regs[0]; return v;
        default: break;
    }

    uint8_t bytes[8];
    for (uint16_t i = 0; i < r->count; i++)
    {
        uint16_t word = regs[m->little_words ? r->count - 1 - i : i];
        bytes[2 * i] = (uint8_t)(word >> 8);
        bytes[2 * i + 1] = (uint8_t)word;
    }
    return value_from_be(type, bytes);
}

// --- config ------------------------------------------------------------------

// Optional "area" key; checks that it suits the variable's direction and type.
static bool get_area(const cJSON *item, const char *ctx, dir_t dir, area_t *out)
{
    const char *name = NULL;
    if (!json_get_string(item, "area", ctx, &name))
        return false;
    if (!name)
        return true;

    int area = 0;
    while (area < AREA_COUNT && strcmp(area_info[area].name, name) != 0)
        area++;
    if (area == AREA_COUNT)
    {
        log_error("%s.area: unknown area '%s' (expected: holding, coil, input_register, discrete_input)",
                  ctx, name);
        return false;
    }
    if (dir == DIR_INPUT && area_info[area].read_only)
    {
        log_error("%s.area: '%s' is read-only in Modbus; inputs can use holding or coil", ctx, name);
        return false;
    }
    *out = (area_t)area;
    return true;
}

static bool parse_regs(modbus_conn_t *m, const cJSON *arr, const char *key, dir_t dir)
{
    static const char *const keys[] = {"var_id", "name", "area", "address", "type", NULL};
    bool ok = true;
    int index = 0;
    const cJSON *item;

    cJSON_ArrayForEach(item, arr)
    {
        char ctx[256];
        snprintf(ctx, sizeof(ctx), "%s.%s[%d]", m->conn, key, index++);

        const char *id = NULL, *label = NULL;
        uint32_t address = 0;
        type_t type = TYPE_UINT16;
        area_t area = AREA_HOLDING;
        if (!cJSON_IsObject(item))
        {
            log_error("%s: must be an object", ctx);
            ok = false;
            continue;
        }
        bool item_ok = json_check_keys(item, ctx, keys);
        item_ok &= json_need_string(item, "var_id", ctx, &id);
        item_ok &= json_get_string(item, "name", ctx, &label); // optional description
        (void)label;
        item_ok &= json_need_uint(item, "address", ctx, 0, 65535, &address);
        item_ok &= json_need_type(item, ctx, &type);
        item_ok &= get_area(item, ctx, dir, &area);
        if (!item_ok)
        {
            ok = false;
            continue;
        }

        if (area_info[area].bits && type != TYPE_BOOL)
        {
            log_error("%s.type: must be bool, area '%s' holds single bits", ctx, area_info[area].name);
            ok = false;
            continue;
        }

        uint16_t count = area_info[area].bits ? 1 : reg_count(type);
        if (address + count > 65536)
        {
            log_error("%s: %s at address %u goes past register 65535", ctx, type_name(type), address);
            ok = false;
            continue;
        }

        var_t *var = conn_add_var(ctx, id, type, dir);
        if (!var)
        {
            ok = false;
            continue;
        }
        m->regs[m->count++] = (reg_t){
            .var = var, .area = area, .address = (uint16_t)address, .count = count};
    }
    return ok;
}

static bool check_overlaps(const modbus_conn_t *m)
{
    bool ok = true;
    for (size_t i = 0; i < m->count; i++)
    {
        for (size_t j = i + 1; j < m->count; j++)
        {
            const reg_t *a = &m->regs[i], *b = &m->regs[j];
            if (a->area == b->area && a->address < b->address + b->count &&
                b->address < a->address + a->count)
            {
                log_error("%s: '%s' (%ss %u..%u) overlaps '%s' (%ss %u..%u)", m->conn,
                          var_id(a->var), area_info[a->area].label, a->address, a->address + a->count - 1,
                          var_id(b->var), area_info[b->area].label, b->address, b->address + b->count - 1);
                ok = false;
            }
        }
    }
    return ok;
}

static int by_address(const void *a, const void *b)
{
    const reg_t *ra = a, *rb = b;
    return ra->area != rb->area ? (int)ra->area - (int)rb->area : (int)ra->address - (int)rb->address;
}

static void modbus_destroy(void *self)
{
    modbus_conn_t *m = self;
    if (m->ctx)
        modbus_free(m->ctx);
    free(m->regs);
    free(m);
}

static modbus_t *new_context(const char *conn, const cJSON *spec)
{
    const char *host = NULL, *device = NULL;
    bool ok = json_get_string(spec, "host", conn, &host);
    ok &= json_get_string(spec, "device", conn, &device);
    if (!ok)
        return NULL;
    if (!host == !device)
    {
        log_error("%s: set either 'host' (Modbus TCP) or 'device' (Modbus RTU)", conn);
        return NULL;
    }

    static const char *const serial_keys[] = {"baud", "parity", "data_bits", "stop_bits"};
    for (size_t i = 0; i < 4; i++)
    {
        if (host && cJSON_GetObjectItemCaseSensitive(spec, serial_keys[i]))
        {
            log_error("%s.%s: only valid with 'device' (Modbus RTU)", conn, serial_keys[i]);
            ok = false;
        }
    }
    if (device && cJSON_GetObjectItemCaseSensitive(spec, "port"))
    {
        log_error("%s.port: only valid with 'host' (Modbus TCP)", conn);
        ok = false;
    }

    modbus_t *ctx = NULL;
    if (host)
    {
        uint32_t port = 502;
        ok &= json_get_uint(spec, "port", conn, 1, 65535, &port);
        if (!ok)
            return NULL;
        char service[8];
        snprintf(service, sizeof(service), "%u", port);
        ctx = modbus_new_tcp_pi(host, service);
    }
    else
    {
        uint32_t baud = 9600, data_bits = 8, stop_bits = 1;
        const char *parity = "N";
        ok &= json_get_uint(spec, "baud", conn, 1, 4000000, &baud);
        ok &= json_get_uint(spec, "data_bits", conn, 5, 8, &data_bits);
        ok &= json_get_uint(spec, "stop_bits", conn, 1, 2, &stop_bits);
        ok &= json_get_string(spec, "parity", conn, &parity);
        if (ok && strcmp(parity, "N") != 0 && strcmp(parity, "E") != 0 && strcmp(parity, "O") != 0)
        {
            log_error("%s.parity: must be \"N\", \"E\" or \"O\"", conn);
            ok = false;
        }
        if (!ok)
            return NULL;
        ctx = modbus_new_rtu(device, (int)baud, parity[0], (int)data_bits, (int)stop_bits);
    }

    if (!ctx)
        log_error("%s: %s", conn, modbus_strerror(errno));
    return ctx;
}

static void *modbus_create(const char *conn, const cJSON *spec, uint32_t *period_ms)
{
    static const char *const keys[] = {
        "protocol", "host", "port", "device", "baud", "parity", "data_bits", "stop_bits",
        "slave_id", "period_ms", "word_order", "inputs", "outputs", NULL};

    modbus_conn_t *m = calloc(1, sizeof(*m));
    if (!m)
        return NULL;
    m->conn = conn;

    const cJSON *inputs = NULL, *outputs = NULL;
    const char *word_order = "big";
    uint32_t slave_id = 1;
    *period_ms = 100;

    bool ok = json_check_keys(spec, conn, keys);
    ok &= json_get_uint(spec, "slave_id", conn, 0, 255, &slave_id);
    ok &= json_get_uint(spec, "period_ms", conn, 1, 3600000, period_ms);
    ok &= json_get_string(spec, "word_order", conn, &word_order);
    ok &= json_get_array(spec, "inputs", conn, &inputs);
    ok &= json_get_array(spec, "outputs", conn, &outputs);

    if (strcmp(word_order, "big") != 0 && strcmp(word_order, "little") != 0)
    {
        log_error("%s.word_order: must be \"big\" (high word first) or \"little\"", conn);
        ok = false;
    }
    m->little_words = strcmp(word_order, "little") == 0;

    m->ctx = new_context(conn, spec);
    ok &= m->ctx != NULL;
    if (m->ctx && modbus_set_slave(m->ctx, (int)slave_id) != 0)
    {
        log_error("%s.slave_id: %u is not valid here", conn, slave_id);
        ok = false;
    }

    // Keep validating after an error so that one run reports every problem.
    size_t total = (size_t)cJSON_GetArraySize(inputs) + (size_t)cJSON_GetArraySize(outputs);
    if (total == 0)
    {
        log_error("%s: no inputs or outputs defined", conn);
        ok = false;
    }
    else if (!(m->regs = calloc(total, sizeof(*m->regs))))
    {
        ok = false;
    }
    else
    {
        ok &= parse_regs(m, inputs, "inputs", DIR_INPUT);
        m->input_count = m->count;
        ok &= parse_regs(m, outputs, "outputs", DIR_OUTPUT);
        ok &= check_overlaps(m);
        // Sorting lets more outputs share a request. Inputs keep the order of the
        // config, because the order of writes can matter to the device.
        qsort(m->regs + m->input_count, m->count - m->input_count, sizeof(*m->regs), by_address);
    }

    if (!ok)
    {
        modbus_destroy(m);
        return NULL;
    }
    return m;
}

// --- runtime -----------------------------------------------------------------

static int modbus_connect_(void *self, char *err, size_t err_len)
{
    modbus_conn_t *m = self;
    if (modbus_connect(m->ctx) != 0)
    {
        snprintf(err, err_len, "%s", modbus_strerror(errno));
        return -1;
    }
    return 0;
}

// Modbus exceptions are answers from a live device (e.g. illegal address):
// a problem with that variable, not with the link.
static bool is_exception(int e)
{
    return e >= EMBXILFUN && e <= EMBXGTAR;
}

// How many variables starting at `r` fit in one request: neighbours in the same
// area, up to the protocol's limit.
static size_t group_size(const reg_t *r, const reg_t *end, bool write)
{
    bool bits = area_info[r->area].bits;
    int max = write ? (bits ? MODBUS_MAX_WRITE_BITS : MODBUS_MAX_WRITE_REGISTERS)
                    : (bits ? MODBUS_MAX_READ_BITS : MODBUS_MAX_READ_REGISTERS);
    int total = r->count;
    size_t n = 1;

    if (r->failing || r->alone)
        return 1;
    for (const reg_t *q = r + 1; q < end; q++, n++)
    {
        if (q->area != r->area || q->address != r->address + total || total + q->count > max ||
            q->failing || q->alone || (write && !q->ready))
            break;
        total += q->count;
    }
    return n;
}

// Writes or reads `n` neighbouring variables in one request. Returns -1 on error (see errno).
static int transfer(modbus_conn_t *m, const reg_t *r, size_t n, bool write)
{
    uint16_t regs[MODBUS_MAX_READ_REGISTERS] = {0};
    uint8_t bits[MODBUS_MAX_READ_BITS] = {0};
    const bool is_bits = area_info[r->area].bits;
    const int address = r->address;
    const int total = r[n - 1].address + r[n - 1].count - address;
    int rc = -1;

    if (write)
    {
        for (size_t i = 0; i < n; i++)
        {
            if (is_bits)
                bits[i] = r[i].value.b;
            else
                encode(m, &r[i], &regs[r[i].address - address]);
        }
        if (!is_bits)
            rc = modbus_write_registers(m->ctx, address, total, regs);
        else if (n == 1)
            rc = modbus_write_bit(m->ctx, address, bits[0]);
        else
            rc = modbus_write_bits(m->ctx, address, total, bits);
        return rc == total ? 0 : -1;
    }

    switch (r->area)
    {
        case AREA_COIL:           rc = modbus_read_bits(m->ctx, address, total, bits); break;
        case AREA_DISCRETE_INPUT: rc = modbus_read_input_bits(m->ctx, address, total, bits); break;
        case AREA_INPUT_REGISTER: rc = modbus_read_input_registers(m->ctx, address, total, regs); break;
        default:                  rc = modbus_read_registers(m->ctx, address, total, regs); break;
    }
    if (rc != total)
        return -1;

    vars_lock();
    for (size_t i = 0; i < n; i++)
        var_set(r[i].var, is_bits ? (value_t){.b = bits[i] != 0}
                                  : decode(m, &r[i], &regs[r[i].address - address]));
    vars_unlock();
    return 0;
}

// One variable in its own request. Returns -1 if the link is lost (see errno).
static int transfer_one(modbus_conn_t *m, reg_t *r, bool write)
{
    if (transfer(m, r, 1, write) == 0)
    {
        conn_report(m->conn, var_id(r->var), &r->failing, NULL);
        return 0;
    }
    int e = errno;
    if (!is_exception(e))
        return -1;

    char problem[160];
    snprintf(problem, sizeof(problem), "%s %s %u: %s", write ? "cannot write" : "cannot read",
             area_info[r->area].label, r->address, modbus_strerror(e));
    conn_report(m->conn, var_id(r->var), &r->failing, problem);
    return 0;
}

static void stop_grouping(const modbus_conn_t *m, reg_t *r, size_t n)
{
    log_info("%s: the device does not accept %ss %u..%u in one request, using one per variable",
             m->conn, area_info[r->area].label, r->address, r[n - 1].address + r[n - 1].count - 1);
    for (size_t i = 0; i < n; i++)
        r[i].alone = true;
}

// Neighbours in one request. If the device refuses it, falls back to one request
// per variable, so that one bad address does not affect the others: it is then
// marked as failing and left out of the next group.
static int transfer_group(modbus_conn_t *m, reg_t *r, size_t n, bool write)
{
    if (transfer(m, r, n, write) == 0)
    {
        r->proven = n;
        return 0;
    }

    int e = errno;
    bool worked_before = r->proven >= n;
    r->proven = 0;
    if (!is_exception(e))
    {
        // Some devices don't answer a request that is too long for them. Without
        // this, ammio would reconnect and send the same request forever.
        if (!worked_before)
            stop_grouping(m, r, n);
        errno = e;
        return -1;
    }

    bool any_failing = false;
    for (size_t i = 0; i < n; i++)
    {
        if (transfer_one(m, &r[i], write) != 0)
            return -1;
        any_failing |= r[i].failing;
    }
    if (!any_failing && !worked_before)
        stop_grouping(m, r, n); // every address is fine, so the group itself is the problem
    return 0;
}

static int modbus_cycle(void *self, char *err, size_t err_len)
{
    modbus_conn_t *m = self;
    const reg_t *inputs_end = m->regs + m->input_count, *end = m->regs + m->count;

    // One snapshot of all inputs, so that a batch write goes out within one cycle.
    vars_lock();
    for (reg_t *r = m->regs; r < inputs_end; r++)
    {
        r->ready = var_is_set(r->var);
        r->value = var_get(r->var, NULL);
    }
    vars_unlock();

    for (reg_t *r = m->regs; r < end;)
    {
        bool write = r < inputs_end;
        if (write && !r->ready)
        {
            r++; // no value yet: leave the device's own value alone
            continue;
        }
        size_t n = group_size(r, write ? inputs_end : end, write);
        int rc = n > 1 ? transfer_group(m, r, n, write) : transfer_one(m, r, write);
        if (rc != 0)
        {
            snprintf(err, err_len, "%s", modbus_strerror(errno));
            return -1;
        }
        r += n;
    }
    return 0;
}

static void modbus_disconnect(void *self)
{
    modbus_close(((modbus_conn_t *)self)->ctx);
}

const protocol_t modbus_protocol = {
    .name = "modbus",
    .create = modbus_create,
    .connect = modbus_connect_,
    .cycle = modbus_cycle,
    .disconnect = modbus_disconnect,
    .destroy = modbus_destroy,
};
