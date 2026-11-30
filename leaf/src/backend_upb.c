/* Copyright (c) 2026 The microtel Authors.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The upb encoder backend (docs/leaf-concentrator-design.md §2.2), the part
 * every signal's request shares: the arena, the KeyValue, AnyValue, Resource
 * and InstrumentationScope messages, and delivery to the sink. Each signal's
 * request is in its own file (backend_upb_trace.c); only the upb backend's
 * own files include upb headers. Compiled in every build.
 *
 * A request is built with the generated accessors under gen/, in one arena
 * per call, and serialised with upb_Encode. upb writes each message's fields
 * in its MiniTable order, which the generator sorts by field number, so the
 * output is in ascending field-number order (§2.3 rule 1). Strings are not
 * copied into the arena: they alias the record buffer, which outlives the
 * call.
 *
 * With a caller-supplied scratch buffer the arena gets an allocator that
 * refuses every request, so running out of scratch fails the encode instead
 * of touching the heap. That allocator must not be NULL: the vendored upb
 * v29.4 declares a NULL allocator "fixed-size", but on exhausting a
 * caller-supplied initial block it calls through the NULL allocator anyway
 * (third_party/upb/upb/mem/arena.c, _upb_Arena_AllocBlock).
 */

#include "backend_upb.h"

#include "upb/mem/alloc.h"
#include "upb/message/accessors.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* The fixed-scratch allocator: never allocates, frees nothing. */
static void* refuse_alloc(upb_alloc* alloc, void* ptr, size_t oldsize, size_t size)
{
    (void)alloc;
    (void)ptr;
    (void)oldsize;
    (void)size;
    return NULL;
}

static upb_alloc s_refuse = {&refuse_alloc};

/* AnyValue.double_value */
#define ANY_VALUE_DOUBLE_FIELD 4u

upb_Arena* microtel_leaf_internal_upb_arena(void* scratch, size_t scratch_size)
{
    return scratch != NULL ? upb_Arena_Init(scratch, scratch_size, &s_refuse) : upb_Arena_New();
}

int microtel_leaf_internal_upb_set_double_bits(upb_Message* msg,
                                               const upb_MiniTable* mt,
                                               uint32_t number,
                                               uint64_t bits)
{
    const upb_MiniTableField* f = upb_MiniTable_FindFieldByNumber(mt, number);
    if (f == NULL)
    {
        return 0;
    }
    upb_Message_SetBaseField(msg, f, &bits);
    return 1;
}

int microtel_leaf_internal_upb_set_kv(opentelemetry_proto_common_v1_KeyValue* out,
                                      const microtel_leaf_kv_t* kv,
                                      upb_Arena* arena)
{
    opentelemetry_proto_common_v1_AnyValue* value;
    uint64_t bits;
    if (out == NULL)
    {
        return 0;
    }
    opentelemetry_proto_common_v1_KeyValue_set_key(out, view(kv->key, kv->key_len));
    value = opentelemetry_proto_common_v1_KeyValue_mutable_value(out, arena);
    if (value == NULL)
    {
        return 0;
    }
    switch (kv->type)
    {
        case MICROTEL_LEAF_VALUE_BOOL:
            opentelemetry_proto_common_v1_AnyValue_set_bool_value(value, kv->value.b != 0);
            break;
        case MICROTEL_LEAF_VALUE_INT64:
            opentelemetry_proto_common_v1_AnyValue_set_int_value(value, kv->value.i);
            break;
        case MICROTEL_LEAF_VALUE_DOUBLE:
            /* By its bits: passing kv->value.d by value lets an x87 FPU
             * quiet a signalling NaN. */
            memcpy(&bits, &kv->value.d, sizeof(bits));
            return microtel_leaf_internal_upb_set_double_bits(
                (upb_Message*)value,
                &opentelemetry__proto__common__v1__AnyValue_msg_init,
                ANY_VALUE_DOUBLE_FIELD,
                bits);
        default:
            opentelemetry_proto_common_v1_AnyValue_set_string_value(
                value, view(kv->value.s.ptr, kv->value.s.len));
            break;
    }
    return 1;
}

int microtel_leaf_internal_upb_set_resource(const microtel_leaf_internal_batch* batch,
                                            opentelemetry_proto_resource_v1_Resource* res,
                                            upb_Arena* arena)
{
    microtel_leaf_internal_cursor c = {0u, 0u};
    microtel_leaf_kv_t kv;
    int ok = res != NULL;
    while (ok && microtel_leaf_internal_next_resource_attr(batch, &c, &kv))
    {
        ok = microtel_leaf_internal_upb_set_kv(
            opentelemetry_proto_resource_v1_Resource_add_attributes(res, arena), &kv, arena);
    }
    return ok;
}

void microtel_leaf_internal_upb_set_scope(const microtel_leaf_internal_batch* batch,
                                          opentelemetry_proto_common_v1_InstrumentationScope* scope)
{
    opentelemetry_proto_common_v1_InstrumentationScope_set_name(
        scope, view(batch->scope_name, batch->scope_name_len));
    opentelemetry_proto_common_v1_InstrumentationScope_set_version(
        scope, view(batch->scope_version, batch->scope_version_len));
}

microtel_leaf_status_t microtel_leaf_internal_upb_deliver(const microtel_leaf_internal_sink* sink,
                                                          const char* bytes,
                                                          size_t size)
{
    if (sink->write != NULL)
    {
        return sink->write(sink->write_ctx, (const uint8_t*)bytes, size) == 0
                   ? MICROTEL_LEAF_OK
                   : MICROTEL_LEAF_ERR_ENCODE;
    }
    if (size > sink->cap)
    {
        return MICROTEL_LEAF_ERR_BUFFER_SMALL;
    }
    memcpy(sink->buf, bytes, size);
    return MICROTEL_LEAF_OK;
}
