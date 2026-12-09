#include <ruby.h>
#include <ruby/thread.h>

#include <clickhouse/client.h>
#include <clickhouse/columns/array.h>
#include <clickhouse/columns/date.h>
#include <clickhouse/columns/decimal.h>
#include <clickhouse/columns/enum.h>
#include <clickhouse/columns/factory.h>
#include <clickhouse/columns/json.h>
#include <clickhouse/columns/lowcardinality.h>
#include <clickhouse/columns/map.h>
#include <clickhouse/columns/numeric.h>
#include <clickhouse/columns/nullable.h>
#include <clickhouse/columns/string.h>
#include <clickhouse/columns/tuple.h>
#include <clickhouse/exceptions.h>
#include <clickhouse/types/types.h>

#ifdef CHN_WITH_OPENSSL
#include <openssl/crypto.h>
#include <openssl/ssl.h>
#endif

#include <chrono>
#include <cstdint>
#include <exception>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

using namespace clickhouse;

static VALUE rb_mClickhouseNative;
static VALUE rb_cClient;

static VALUE err_base, err_connection, err_timeout, err_protocol,
             err_server, err_encoder, err_decoder, err_unsupported;
static VALUE err_tls = Qnil;
static VALUE err_tls_unavailable = Qnil;

// Internal exceptions used to tag encoder / decoder failures and drive
// them through raise_mapped_ex -> err_encoder / err_unsupported /
// err_decoder without rb_raising from inside a try block. Critically,
// throwing (instead of rb_raise) lets the outer catch run
// ResetConnection() so the pooled client doesn't stay mid-packet.
namespace chn {
class EncoderFailure : public clickhouse::Error {
    using clickhouse::Error::Error;
};
class UnsupportedType : public clickhouse::Error {
    using clickhouse::Error::Error;
};
class DecoderFailure : public clickhouse::Error {
    using clickhouse::Error::Error;
};
}  // namespace chn

// ------------------------------------------------------------------
// Error mapping
// ------------------------------------------------------------------

static void raise_mapped_ex(const std::exception& e) {
    if (auto* se = dynamic_cast<const ServerException*>(&e)) {
        const auto& exc = se->GetException();
        VALUE err = rb_exc_new_cstr(err_server, exc.display_text.c_str());
        rb_ivar_set(err, rb_intern("@server_code"), INT2NUM(exc.code));
        rb_ivar_set(err, rb_intern("@server_name"),
                    rb_utf8_str_new(exc.name.data(), exc.name.size()));
        rb_ivar_set(err, rb_intern("@server_stacktrace"),
                    rb_utf8_str_new(exc.stack_trace.data(), exc.stack_trace.size()));
        rb_exc_raise(err);
    }
    if (dynamic_cast<const chn::EncoderFailure*>(&e)) {
        rb_raise(err_encoder, "%s", e.what());
    }
    if (dynamic_cast<const chn::UnsupportedType*>(&e)) {
        rb_raise(err_unsupported, "%s", e.what());
    }
    if (dynamic_cast<const chn::DecoderFailure*>(&e)) {
        rb_raise(err_decoder, "%s", e.what());
    }
    if (dynamic_cast<const ProtocolError*>(&e)) {
        rb_raise(err_protocol, "%s", e.what());
    }
    // TLS handshake / verification failures and reads on a TLS socket that
    // the peer closed all surface as OpenSSLError (not std::system_error), so
    // without this they would arrive as the bare base class and the pool
    // would neither discard the client nor retry on a stale connection.
    if (dynamic_cast<const OpenSSLError*>(&e)) {
        rb_raise(err_tls, "%s", e.what());
    }
    if (dynamic_cast<const UnimplementedError*>(&e)) {
        rb_raise(err_unsupported, "%s", e.what());
    }
    if (dynamic_cast<const ValidationError*>(&e)) {
        rb_raise(err_decoder, "%s", e.what());
    }
    if (auto* se = dynamic_cast<const std::system_error*>(&e)) {
        auto code = se->code();
        if (code == std::errc::timed_out || code == std::errc::connection_aborted) {
            rb_raise(err_timeout, "%s", e.what());
        }
        rb_raise(err_connection, "%s", e.what());
    }
    rb_raise(err_base, "%s", e.what());
}

// ------------------------------------------------------------------
// Type codec (value decoder)
// ------------------------------------------------------------------

static int64_t pow10_i64(size_t n) {
    int64_t r = 1;
    for (size_t i = 0; i < n; i++) r *= 10;
    return r;
}

static VALUE value_at(const ColumnRef& col, size_t idx, const std::string& declared_type = {}) {
    // clickhouse-cpp normalises Bool -> UInt8 at column-construction time,
    // so at the codec layer we see UInt8 and can't tell Bool apart without
    // the declared type string that came over the wire. The patched vendor
    // tree preserves it on Block; we consume it here for top-level columns.
    // Nested occurrences (Array(Bool), Map(_, Bool)) are not handled — the
    // declared type for nested children is not threaded through recursion.
    if (declared_type == "Bool") {
        return col->As<ColumnUInt8>()->At(idx) ? Qtrue : Qfalse;
    }
    if (declared_type == "Nullable(Bool)") {
        auto n = col->As<ColumnNullable>();
        if (n->IsNull(idx)) return Qnil;
        return n->Nested()->As<ColumnUInt8>()->At(idx) ? Qtrue : Qfalse;
    }

    auto type = col->Type();
    switch (type->GetCode()) {
        case Type::Int8:    return INT2NUM(col->As<ColumnInt8>()->At(idx));
        case Type::Int16:   return INT2NUM(col->As<ColumnInt16>()->At(idx));
        case Type::Int32:   return INT2NUM(col->As<ColumnInt32>()->At(idx));
        case Type::Int64:   return LL2NUM(col->As<ColumnInt64>()->At(idx));
        case Type::UInt8:   return UINT2NUM(col->As<ColumnUInt8>()->At(idx));
        case Type::UInt16:  return UINT2NUM(col->As<ColumnUInt16>()->At(idx));
        case Type::UInt32:  return UINT2NUM(col->As<ColumnUInt32>()->At(idx));
        case Type::UInt64:  return ULL2NUM(col->As<ColumnUInt64>()->At(idx));
        case Type::Float32: return DBL2NUM(col->As<ColumnFloat32>()->At(idx));
        case Type::Float64: return DBL2NUM(col->As<ColumnFloat64>()->At(idx));

        case Type::Decimal:
        case Type::Decimal32:
        case Type::Decimal64:
        case Type::Decimal128: {
            // ClickHouse stores decimals as scaled integers. clickhouse-cpp
            // returns them as Int128. To preserve precision, we format the
            // unscaled int into a string at the column's scale and construct
            // a BigDecimal from it.
            auto dec = col->As<ColumnDecimal>();
            auto unscaled = dec->At(idx);  // Int128 (absl::int128)
            size_t scale = type->As<DecimalType>()->GetScale();

            bool neg = unscaled < 0;
            absl::uint128 mag = neg
                ? absl::uint128(-static_cast<absl::int128>(unscaled))
                : absl::uint128(static_cast<absl::int128>(unscaled));

            // Render magnitude in base 10, then place the decimal point.
            char buf[48];
            int len = 0;
            if (mag == absl::uint128(0)) {
                buf[len++] = '0';
            } else {
                while (mag > absl::uint128(0)) {
                    absl::uint128 q = mag / absl::uint128(10);
                    absl::uint128 r = mag - q * absl::uint128(10);
                    buf[len++] = '0' + static_cast<int>(absl::Uint128Low64(r));
                    mag = q;
                }
            }
            // Pad with leading zeros so we have at least scale+1 digits.
            while (static_cast<size_t>(len) <= scale) buf[len++] = '0';

            std::string out;
            out.reserve(len + 3);
            if (neg) out.push_back('-');
            for (int i = len - 1; i >= 0; i--) {
                if (scale > 0 && static_cast<size_t>(i) == scale - 1) {
                    // Insert decimal point before the last `scale` digits.
                    out.push_back('.');
                }
                out.push_back(buf[i]);
            }

            VALUE rb_cBigDecimal = rb_const_get(rb_cObject, rb_intern("BigDecimal"));
            return rb_funcall(rb_cBigDecimal, rb_intern("BigDecimal"), 1,
                              rb_utf8_str_new(out.data(), out.size()));
        }

        case Type::String: {
            auto sv = col->As<ColumnString>()->At(idx);
            return rb_utf8_str_new(sv.data(), sv.size());
        }
        case Type::FixedString: {
            auto sv = col->As<ColumnFixedString>()->At(idx);
            return rb_utf8_str_new(sv.data(), sv.size());
        }

        case Type::JSON: {
            // clickhouse-cpp's ColumnJSON is string-backed (it relies on the
            // server's output_format_native_write_json_as_string). Decode the
            // raw JSON text into a Ruby object so a JSON column reads back like
            // Map does — a Hash — rather than a string the caller must re-parse.
            auto sv = col->As<ColumnJSON>()->At(idx);
            VALUE str = rb_utf8_str_new(sv.data(), sv.size());
            VALUE rb_mJSON = rb_const_get(rb_cObject, rb_intern("JSON"));
            return rb_funcall(rb_mJSON, rb_intern("parse"), 1, str);
        }

        case Type::Date: {
            // Return a Ruby Date so as_json/to_s gives "YYYY-MM-DD" instead of
            // a full ISO8601 timestamp. CH Date is days since 1970-01-01 UTC.
            std::time_t t = col->As<ColumnDate>()->At(idx);
            long days = static_cast<long>(t / 86400);
            VALUE rb_cDate = rb_const_get(rb_cObject, rb_intern("Date"));
            return rb_funcall(rb_cDate, rb_intern("jd"), 1, LONG2NUM(days + 2440588));
        }
        case Type::Date32: {
            std::time_t t = col->As<ColumnDate32>()->At(idx);
            long days = static_cast<long>(t / 86400);
            VALUE rb_cDate = rb_const_get(rb_cObject, rb_intern("Date"));
            return rb_funcall(rb_cDate, rb_intern("jd"), 1, LONG2NUM(days + 2440588));
        }
        case Type::DateTime: {
            auto t = col->As<ColumnDateTime>()->At(idx);
            VALUE rb_t = rb_time_new(t, 0);
            rb_funcall(rb_t, rb_intern("utc"), 0);
            return rb_t;
        }
        case Type::DateTime64: {
            auto ct = col->As<ColumnDateTime64>();
            int64_t ticks = ct->At(idx);
            size_t prec = type->As<DateTime64Type>()->GetPrecision();
            int64_t denom = pow10_i64(prec);
            int64_t secs = ticks / denom;
            int64_t frac = ticks % denom;
            int64_t usec = (prec <= 6) ? frac * pow10_i64(6 - prec)
                                       : frac / pow10_i64(prec - 6);
            VALUE rb_t = rb_time_new(secs, usec);
            rb_funcall(rb_t, rb_intern("utc"), 0);
            return rb_t;
        }

        case Type::Array: {
            auto arr = col->As<ColumnArray>();
            auto inner = arr->GetAsColumn(idx);
            size_t sz = inner->Size();
            VALUE ary = rb_ary_new_capa(sz);
            for (size_t i = 0; i < sz; i++) rb_ary_push(ary, value_at(inner, i));
            return ary;
        }

        case Type::Nullable: {
            auto n = col->As<ColumnNullable>();
            if (n->IsNull(idx)) return Qnil;
            return value_at(n->Nested(), idx);
        }

        case Type::LowCardinality: {
            auto lc = col->As<ColumnLowCardinality>();
            ItemView item = lc->GetItem(idx);
            // For LowCardinality(Nullable(T)), clickhouse-cpp's GetItem returns
            // a default-constructed ItemView (type == Void) for null rows.
            if (item.type == Type::Void) return Qnil;
            auto sv = item.AsBinaryData();
            return rb_utf8_str_new(sv.data(), sv.size());
        }

        case Type::Map: {
            auto map_col = col->As<ColumnMap>();
            auto tuples = map_col->GetAsColumn(idx);
            auto tuple = tuples->As<ColumnTuple>();
            if (!tuple || tuple->TupleSize() != 2) {
                throw chn::DecoderFailure("clickhouse-native: malformed Map column");
            }
            auto keys = (*tuple)[0];
            auto vals = (*tuple)[1];
            size_t n = keys->Size();
            VALUE h = rb_hash_new();
            for (size_t i = 0; i < n; i++) {
                rb_hash_aset(h, value_at(keys, i), value_at(vals, i));
            }
            return h;
        }

        case Type::Tuple: {
            auto t = col->As<ColumnTuple>();
            size_t sz = t->TupleSize();
            VALUE ary = rb_ary_new_capa(sz);
            for (size_t i = 0; i < sz; i++) rb_ary_push(ary, value_at((*t)[i], idx));
            return ary;
        }

        case Type::Enum8: {
            auto sv = col->As<ColumnEnum8>()->NameAt(idx);
            return ID2SYM(rb_intern2(sv.data(), sv.size()));
        }
        case Type::Enum16: {
            auto sv = col->As<ColumnEnum16>()->NameAt(idx);
            return ID2SYM(rb_intern2(sv.data(), sv.size()));
        }

        default:
            throw chn::UnsupportedType(
                std::string("clickhouse-native: unsupported column type ")
                + type->GetName()
                + " (code=" + std::to_string(static_cast<int>(type->GetCode())) + ")");
    }
    return Qnil;
}

// ------------------------------------------------------------------
// Write codec (value encoder for inserts)
// ------------------------------------------------------------------

static void append_value(const ColumnRef& col, VALUE value);

// rb_hash_foreach callback: appends each key/value pair into the columns
// passed via the context pointer. Used by the Map encoder.
struct MapInsertCtx {
    ColumnRef key_col;
    ColumnRef val_col;
};

static int append_map_pair(VALUE key, VALUE val, VALUE arg) {
    auto* ctx = reinterpret_cast<MapInsertCtx*>(arg);
    append_value(ctx->key_col, key);
    append_value(ctx->val_col, val);
    return ST_CONTINUE;
}

// Append a zero/default value; used for the nested column of Nullable when
// the flag is set to null. We never expose these bytes to the caller.
static void append_default(const ColumnRef& col) {
    auto type = col->Type();
    switch (type->GetCode()) {
        case Type::Int8:    col->As<ColumnInt8>()->Append(0); return;
        case Type::Int16:   col->As<ColumnInt16>()->Append(0); return;
        case Type::Int32:   col->As<ColumnInt32>()->Append(0); return;
        case Type::Int64:   col->As<ColumnInt64>()->Append(0); return;
        case Type::UInt8:   col->As<ColumnUInt8>()->Append(0); return;
        case Type::UInt16:  col->As<ColumnUInt16>()->Append(0); return;
        case Type::UInt32:  col->As<ColumnUInt32>()->Append(0); return;
        case Type::UInt64:  col->As<ColumnUInt64>()->Append(0); return;
        case Type::Float32: col->As<ColumnFloat32>()->Append(0); return;
        case Type::Float64: col->As<ColumnFloat64>()->Append(0); return;
        case Type::String:      col->As<ColumnString>()->Append(std::string_view()); return;
        case Type::FixedString: col->As<ColumnFixedString>()->Append(std::string_view()); return;
        // CH rejects an empty string as JSON; the empty value is "{}".
        case Type::JSON:        col->As<ColumnJSON>()->Append(std::string_view("{}")); return;
        case Type::Date:        col->As<ColumnDate>()->Append(0); return;
        case Type::Date32:      col->As<ColumnDate32>()->Append(0); return;
        case Type::DateTime:    col->As<ColumnDateTime>()->Append(0); return;
        case Type::DateTime64:  col->As<ColumnDateTime64>()->Append(0); return;
        case Type::Decimal:
        case Type::Decimal32:
        case Type::Decimal64:
        case Type::Decimal128:   col->As<ColumnDecimal>()->Append(std::string("0")); return;
        case Type::LowCardinality: {
            auto nested_type = type->As<LowCardinalityType>()->GetNestedType();
            bool nullable = nested_type->GetCode() == Type::Nullable;
            if (!nullable) {
                auto lct = col->AsStrict<ColumnLowCardinalityT<ColumnString>>();
                lct->Append(std::string_view());
            } else {
                auto tmp_inner = std::make_shared<ColumnString>();
                auto tmp_nulls = std::make_shared<ColumnUInt8>();
                tmp_inner->Append(std::string_view());
                tmp_nulls->Append(1);
                auto tmp = std::make_shared<ColumnNullable>(tmp_inner, tmp_nulls);
                col->As<ColumnLowCardinality>()->Append(tmp);
            }
            return;
        }
        case Type::Array: {
            auto inner_type = type->As<ArrayType>()->GetItemType();
            auto inner_col = CreateColumnByType(inner_type->GetName());
            col->As<ColumnArray>()->AppendAsColumn(inner_col);
            return;
        }
        default:
            throw chn::EncoderFailure(
                "no default value for Nullable(" + type->GetName() + ")");
    }
}

// Detect a trailing timezone indicator: "Z", "+HHMM", "+HH:MM", or the
// same with '-' (anywhere after the date portion, so the '-' inside
// "YYYY-MM-DD" doesn't match). Used to decide whether a naked timestamp
// string should be forced to UTC.
static bool has_trailing_tz(const char* s, size_t len) {
    if (len == 0) return false;
    if (s[len - 1] == 'Z' || s[len - 1] == 'z') return true;
    // walk backwards for a '+' or '-' within the last 6 chars (HH:MM / HHMM)
    size_t limit = len > 6 ? len - 6 : 0;
    for (size_t i = len; i-- > limit; ) {
        if (i < 11) break;  // position must be past "YYYY-MM-DD "
        if (s[i] == '+' || s[i] == '-') return true;
    }
    return false;
}

// For Date columns: normalise the value to its UTC-midnight epoch so the
// calendar day is preserved regardless of the process's local timezone.
// Handles Date, DateTime, Time, String ("YYYY-MM-DD" etc.), Integer epoch.
static int64_t coerce_to_date_epoch(VALUE value) {
    if (RB_INTEGER_TYPE_P(value)) return NUM2LL(value);
    VALUE date_src = value;
    if (RB_TYPE_P(value, T_STRING)) {
        VALUE rb_cDate = rb_const_get(rb_cObject, rb_intern("Date"));
        date_src = rb_funcall(rb_cDate, rb_intern("parse"), 1, value);
    } else if (rb_respond_to(value, rb_intern("hour"))) {
        // Time / DateTime: take the wall-clock date portion as UTC midnight.
        // We intentionally ignore the TZ offset here — callers who need
        // strict moment semantics should use DateTime64 instead.
        date_src = value;
    }
    VALUE y = rb_funcall(date_src, rb_intern("year"), 0);
    VALUE m = rb_funcall(date_src, rb_intern("month"), 0);
    VALUE d = rb_funcall(date_src, rb_intern("day"), 0);
    VALUE utc = rb_funcall(rb_cTime, rb_intern("utc"), 3, y, m, d);
    return NUM2LL(rb_funcall(utc, rb_intern("to_i"), 0));
}

// Accepts a Time, a String (parsed via Time.parse), or a numeric (epoch
// seconds). Mirrors how the HTTP gem's JSONEachRow coerced date cells.
//
// Naked timestamp strings (no trailing TZ indicator) are parsed as UTC —
// CH's DateTime64(N, 'UTC') convention. Strings with explicit zones are
// respected.
static VALUE coerce_to_time(VALUE value) {
    if (rb_obj_is_kind_of(value, rb_cTime)) return value;
    if (RB_TYPE_P(value, T_STRING)) {
        const char* p = RSTRING_PTR(value);
        long n = RSTRING_LEN(value);
        VALUE to_parse = value;
        if (!has_trailing_tz(p, n)) {
            std::string with_utc(p, n);
            with_utc.append(" UTC");
            to_parse = rb_utf8_str_new(with_utc.data(), with_utc.size());
        }
        return rb_funcall(rb_cTime, rb_intern("parse"), 1, to_parse);
    }
    if (RB_INTEGER_TYPE_P(value) || RB_FLOAT_TYPE_P(value)) {
        return rb_funcall(rb_cTime, rb_intern("at"), 1, value);
    }
    // Date / DateTime / other responds to to_time
    if (rb_respond_to(value, rb_intern("to_time"))) {
        return rb_funcall(value, rb_intern("to_time"), 0);
    }
    throw chn::EncoderFailure("cannot coerce value to Time");
}

static int64_t time_to_datetime64_ticks(VALUE value, size_t prec) {
    VALUE to_i = rb_funcall(value, rb_intern("to_i"), 0);
    VALUE nsec = rb_funcall(value, rb_intern("nsec"), 0);
    int64_t sec = NUM2LL(to_i);
    int64_t ns = NUM2LL(nsec);
    int64_t total_ns = sec * 1'000'000'000LL + ns;
    if (prec <= 9) return total_ns / pow10_i64(9 - prec);
    return total_ns * pow10_i64(prec - 9);
}

static void append_value(const ColumnRef& col, VALUE value) {
    auto type = col->Type();
    // Graceful nil handling for non-Nullable columns — mirrors how the HTTP
    // gem's JSONEachRow insert silently coerced nil to the column default.
    // Structural types (Nullable/Array/Map/Tuple/LowCardinality) have their
    // own nil semantics handled below.
    if (NIL_P(value)) {
        auto code = type->GetCode();
        // Structural types handle nil via their own semantics below.
        if (code != Type::Nullable && code != Type::Array &&
            code != Type::Map && code != Type::Tuple) {
            append_default(col);
            return;
        }
    }
    // Bool columns come over the wire as UInt8. Ruby true/false are the
    // natural inputs for Bool, so coerce here before the numeric cases run.
    if (value == Qtrue) value = INT2FIX(1);
    else if (value == Qfalse) value = INT2FIX(0);

    // Symbol -> String: common for LowCardinality/String columns where
    // callers naturally use :pt, :eur, etc. Matches how JSON serialization
    // in the HTTP path rendered them.
    if (SYMBOL_P(value)) value = rb_funcall(value, rb_intern("to_s"), 0);

    switch (type->GetCode()) {
        case Type::Int8:    col->As<ColumnInt8>()->Append(NUM2INT(value)); return;
        case Type::Int16:   col->As<ColumnInt16>()->Append(NUM2INT(value)); return;
        case Type::Int32:   col->As<ColumnInt32>()->Append(NUM2INT(value)); return;
        case Type::Int64:   col->As<ColumnInt64>()->Append(NUM2LL(value)); return;
        case Type::UInt8:   col->As<ColumnUInt8>()->Append(NUM2UINT(value)); return;
        case Type::UInt16:  col->As<ColumnUInt16>()->Append(NUM2UINT(value)); return;
        case Type::UInt32:  col->As<ColumnUInt32>()->Append(NUM2UINT(value)); return;
        case Type::UInt64:  col->As<ColumnUInt64>()->Append(NUM2ULL(value)); return;
        case Type::Float32: col->As<ColumnFloat32>()->Append(static_cast<float>(NUM2DBL(value))); return;
        case Type::Float64: col->As<ColumnFloat64>()->Append(NUM2DBL(value)); return;

        case Type::String: {
            StringValue(value);
            col->As<ColumnString>()->Append(
                std::string_view(RSTRING_PTR(value), RSTRING_LEN(value)));
            return;
        }
        case Type::FixedString: {
            StringValue(value);
            col->As<ColumnFixedString>()->Append(
                std::string_view(RSTRING_PTR(value), RSTRING_LEN(value)));
            return;
        }

        case Type::JSON: {
            // A String is taken as already-serialized JSON text and passed
            // through verbatim; anything else (Hash / Array / ...) is rendered
            // via #to_json. nil is handled earlier via append_default ("{}").
            VALUE str = RB_TYPE_P(value, T_STRING)
                ? value
                : rb_funcall(value, rb_intern("to_json"), 0);
            StringValue(str);
            col->As<ColumnJSON>()->Append(
                std::string_view(RSTRING_PTR(str), RSTRING_LEN(str)));
            return;
        }

        case Type::Date:   col->As<ColumnDate>()->Append(static_cast<std::time_t>(coerce_to_date_epoch(value))); return;
        case Type::Date32: col->As<ColumnDate32>()->Append(static_cast<std::time_t>(coerce_to_date_epoch(value))); return;
        case Type::DateTime: {
            VALUE t = coerce_to_time(value);
            col->As<ColumnDateTime>()->Append(static_cast<std::time_t>(NUM2LL(rb_funcall(t, rb_intern("to_i"), 0))));
            return;
        }
        case Type::DateTime64: {
            size_t prec = type->As<DateTime64Type>()->GetPrecision();
            VALUE t = coerce_to_time(value);
            col->As<ColumnDateTime64>()->Append(time_to_datetime64_ticks(t, prec));
            return;
        }

        case Type::Nullable: {
            auto nul = col->As<ColumnNullable>();
            auto nested = nul->Nested();
            if (NIL_P(value)) {
                nul->Append(true);
                append_default(nested);
            } else {
                nul->Append(false);
                append_value(nested, value);
            }
            return;
        }

        case Type::Array: {
            Check_Type(value, T_ARRAY);
            auto inner_type = type->As<ArrayType>()->GetItemType();
            auto inner_col = CreateColumnByType(inner_type->GetName());
            if (!inner_col) {
                throw chn::EncoderFailure(
                    "cannot create column for Array inner type " + inner_type->GetName());
            }
            long n = RARRAY_LEN(value);
            for (long i = 0; i < n; i++) {
                append_value(inner_col, rb_ary_entry(value, i));
            }
            col->As<ColumnArray>()->AppendAsColumn(inner_col);
            return;
        }

        case Type::Decimal:
        case Type::Decimal32:
        case Type::Decimal64:
        case Type::Decimal128: {
            // clickhouse-cpp's Decimal::Append(string) only scales up when a
            // decimal point is present (see columns/decimal.cpp). "1" at
            // scale 8 is parsed as unscaled 1 => 1e-8, not 1. Normalise
            // through BigDecimal#to_s("F") so Integer / Float / BigDecimal
            // all land as a fixed-point string.
            VALUE bd = rb_funcall(rb_cObject, rb_intern("BigDecimal"), 1,
                                  rb_funcall(value, rb_intern("to_s"), 0));
            VALUE str = rb_funcall(bd, rb_intern("to_s"), 1,
                                   rb_utf8_str_new_cstr("F"));
            col->As<ColumnDecimal>()->Append(
                std::string(RSTRING_PTR(str), RSTRING_LEN(str)));
            return;
        }

        case Type::LowCardinality: {
            // Only LowCardinality(String) and LowCardinality(Nullable(String))
            // are supported for insert. Numeric LC dictionaries are rare and
            // can wait.
            auto nested_type = type->As<LowCardinalityType>()->GetNestedType();
            bool nullable = nested_type->GetCode() == Type::Nullable;
            auto inner_type = nullable
                ? nested_type->As<NullableType>()->GetNestedType()
                : nested_type;
            auto inner_code = inner_type->GetCode();
            if (inner_code != Type::String && inner_code != Type::FixedString) {
                throw chn::EncoderFailure(
                    "LowCardinality(" + nested_type->GetName() + ") insert not supported");
            }
            if (!nullable) {
                auto lct = col->AsStrict<ColumnLowCardinalityT<ColumnString>>();
                StringValue(value);
                lct->Append(std::string_view(RSTRING_PTR(value), RSTRING_LEN(value)));
                return;
            }
            // LowCardinality(Nullable(T)): the factory returns base
            // ColumnLowCardinality wrapping ColumnNullable, not the templated
            // T form. Build a one-row ColumnNullable<String> and Append it —
            // the base class handles merging into the LC dictionary.
            auto tmp_inner = std::make_shared<ColumnString>();
            auto tmp_nulls = std::make_shared<ColumnUInt8>();
            if (NIL_P(value)) {
                tmp_inner->Append(std::string_view());
                tmp_nulls->Append(1);
            } else {
                StringValue(value);
                tmp_inner->Append(std::string_view(RSTRING_PTR(value), RSTRING_LEN(value)));
                tmp_nulls->Append(0);
            }
            auto tmp = std::make_shared<ColumnNullable>(tmp_inner, tmp_nulls);
            col->As<ColumnLowCardinality>()->Append(tmp);
            return;
        }

        case Type::Map: {
            // CH's wire format for Map(K, V) is Array(Tuple(K, V)). We build
            // a one-row Map column holding all of this row's pairs and
            // Append it to the target — ColumnMap exposes only Append(map),
            // its underlying ColumnArray is private. Nil is treated as an
            // empty map.
            if (NIL_P(value)) value = rb_hash_new();
            Check_Type(value, T_HASH);
            auto map_type = type->As<MapType>();
            auto key_type = map_type->GetKeyType();
            auto val_type = map_type->GetValueType();

            auto key_col = CreateColumnByType(key_type->GetName());
            auto val_col = CreateColumnByType(val_type->GetName());
            if (!key_col || !val_col) {
                throw chn::EncoderFailure(
                    "cannot create columns for Map(" + key_type->GetName() +
                    ", " + val_type->GetName() + ")");
            }

            MapInsertCtx ctx{key_col, val_col};
            rb_hash_foreach(value, append_map_pair, reinterpret_cast<VALUE>(&ctx));

            auto src_tuple = std::make_shared<ColumnTuple>(
                std::vector<ColumnRef>{key_col, val_col});

            auto seed_tuple = std::make_shared<ColumnTuple>(std::vector<ColumnRef>{
                CreateColumnByType(key_type->GetName()),
                CreateColumnByType(val_type->GetName()),
            });
            auto seed_array = std::make_shared<ColumnArray>(seed_tuple);
            seed_array->AppendAsColumn(src_tuple);

            col->As<ColumnMap>()->Append(std::make_shared<ColumnMap>(seed_array));
            return;
        }

        default:
            throw chn::EncoderFailure(
                "cannot insert into column of type " + type->GetName());
    }
}

// ------------------------------------------------------------------
// Client (TypedData-wrapped Client*)
// ------------------------------------------------------------------

struct CHClient {
    std::unique_ptr<Client> client;
    // Session settings applied to *every* query as per-query settings, rather
    // than a one-time session `SET`. Per-query settings ride each query packet,
    // so they survive a transparent ping_before_query reconnect (a fresh socket
    // would otherwise lose a session-level SET and fall back to server defaults).
    std::vector<std::pair<std::string, std::string>> default_settings;
};

static void ch_client_free(void* p) {
    delete static_cast<CHClient*>(p);
}

static size_t ch_client_size(const void* /*p*/) {
    return sizeof(CHClient);
}

static const rb_data_type_t ch_client_data_type = {
    "ClickhouseNative::Client",
    { NULL, ch_client_free, ch_client_size, },
    NULL, NULL, RUBY_TYPED_FREE_IMMEDIATELY,
};

static CHClient* as_client(VALUE self) {
    CHClient* c;
    TypedData_Get_Struct(self, CHClient, &ch_client_data_type, c);
    return c;
}

static VALUE ch_client_alloc(VALUE klass) {
    auto* c = new CHClient;
    return TypedData_Wrap_Struct(klass, &ch_client_data_type, c);
}

static std::string kwarg_str(VALUE kwargs, const char* key, const char* fallback) {
    ID id = rb_intern(key);
    VALUE v = rb_hash_lookup2(kwargs, ID2SYM(id), Qundef);
    if (v == Qundef || NIL_P(v)) return std::string(fallback);
    return std::string(StringValueCStr(v));
}

static uint16_t kwarg_uint16(VALUE kwargs, const char* key, uint16_t fallback) {
    ID id = rb_intern(key);
    VALUE v = rb_hash_lookup2(kwargs, ID2SYM(id), Qundef);
    if (v == Qundef || NIL_P(v)) return fallback;
    return static_cast<uint16_t>(NUM2UINT(v));
}

static bool kwarg_bool(VALUE kwargs, const char* key, bool fallback) {
    VALUE v = rb_hash_lookup2(kwargs, ID2SYM(rb_intern(key)), Qundef);
    if (v == Qundef) return fallback;
    return RTEST(v);
}

// Like kwarg_bool, but nil means "not set" (keeps the default). Used for the ssl:
// options, where `verify: nil` (e.g. an unset ENV lookup) must not switch the
// certificate check off. kwarg_bool keeps its nil == false behavior for the
// pre-existing options (ping_before_query:, tcp_keepalive:).
static bool kwarg_bool_or_default(VALUE kwargs, const char* key, bool fallback) {
    VALUE v = rb_hash_lookup2(kwargs, ID2SYM(rb_intern(key)), Qundef);
    if (v == Qundef || NIL_P(v)) return fallback;
    return RTEST(v);
}

static unsigned int kwarg_uint(VALUE kwargs, const char* key, unsigned int fallback) {
    VALUE v = rb_hash_lookup2(kwargs, ID2SYM(rb_intern(key)), Qundef);
    if (v == Qundef || NIL_P(v)) return fallback;
    return NUM2UINT(v);
}

static CompressionMethod kwarg_compression(VALUE kwargs) {
    VALUE v = rb_hash_lookup2(kwargs, ID2SYM(rb_intern("compression")), Qundef);
    if (v == Qundef || NIL_P(v)) return CompressionMethod::None;
    ID sym = SYMBOL_P(v) ? SYM2ID(v) : rb_intern(StringValueCStr(v));
    ID none_id = rb_intern("none");
    ID lz4_id  = rb_intern("lz4");
    ID zstd_id = rb_intern("zstd");
    if (sym == none_id) return CompressionMethod::None;
    if (sym == lz4_id)  return CompressionMethod::LZ4;
    if (sym == zstd_id) return CompressionMethod::ZSTD;
    rb_raise(rb_eArgError, "clickhouse-native: unknown compression %s (expected :none, :lz4, :zstd)",
             rb_id2name(sym));
}

// Stringify a Ruby setting value for the binary protocol's QuerySettings
// payload (which is wire-string-typed). Bool maps to "1"/"0" the way the
// HTTP gem rendered it; everything else goes through #to_s.
static std::string stringify_setting_value(VALUE v) {
    if (v == Qtrue)  return "1";
    if (v == Qfalse) return "0";
    VALUE s = rb_funcall(v, rb_intern("to_s"), 0);
    StringValue(s);
    return std::string(RSTRING_PTR(s), RSTRING_LEN(s));
}

static int apply_settings_cb(VALUE key, VALUE val, VALUE arg) {
    auto* q = reinterpret_cast<Query*>(arg);
    VALUE k = SYMBOL_P(key) ? rb_sym2str(key) : key;
    StringValue(k);
    q->SetSetting(
        std::string(RSTRING_PTR(k), RSTRING_LEN(k)),
        QuerySettingsField{stringify_setting_value(val), 0});
    return ST_CONTINUE;
}

// Collect a `settings:` Hash into a client's default_settings vector at
// construction. Values are stringified the same way per-query settings are.
static int collect_setting_cb(VALUE key, VALUE val, VALUE arg) {
    auto* vec = reinterpret_cast<std::vector<std::pair<std::string, std::string>>*>(arg);
    VALUE k = SYMBOL_P(key) ? rb_sym2str(key) : key;
    StringValue(k);
    vec->emplace_back(std::string(RSTRING_PTR(k), RSTRING_LEN(k)), stringify_setting_value(val));
    return ST_CONTINUE;
}

// Read a `settings:` Hash out of the parsed kwargs and stamp each entry
// onto `q` as a per-query setting. No-op if kwargs is nil or settings is
// missing/empty. Raises TypeError if settings is not a Hash.
static void apply_settings(Query& q, VALUE kwargs) {
    if (NIL_P(kwargs)) return;
    VALUE settings = rb_hash_lookup2(kwargs, ID2SYM(rb_intern("settings")), Qnil);
    if (NIL_P(settings)) return;
    Check_Type(settings, T_HASH);
    rb_hash_foreach(settings, apply_settings_cb, reinterpret_cast<VALUE>(&q));
}

// Same as apply_settings, but first defaults
// output_format_native_write_json_as_string=1 so JSON columns come back as
// strings (clickhouse-cpp's ColumnJSON can only read them that way). The flag
// is 0 (not "important"), so servers that don't know the setting ignore it
// instead of erroring. User-supplied settings are applied afterwards and win,
// so callers can still override it.
static void apply_read_settings(Query& q, VALUE kwargs) {
    q.SetSetting("output_format_native_write_json_as_string",
                 QuerySettingsField{"1", 0});
    apply_settings(q, kwargs);
}

// Stamp the client's construction-time `settings:` onto `q`. Marked important
// (flag 1) so an unknown setting name errors — matching the old session `SET`,
// which failed loudly instead of silently ignoring a typo'd setting. Applied
// before per-call settings so an explicit `settings:` on the call still wins.
static void apply_default_settings(Query& q, CHClient* c) {
    for (const auto& kv : c->default_settings) {
        q.SetSetting(kv.first, QuerySettingsField{kv.second, 1});
    }
}

// ------------------------------------------------------------------
// Connect / reconnect, off the GVL
// ------------------------------------------------------------------

namespace {
struct ResetNoGVL {
    Client* client;
    std::exception_ptr err;
    bool ran;
};

struct ConnectNoGVL {
    const ClientOptions* opts;
    std::unique_ptr<Client>* out;
    std::exception_ptr err;
};
}  // namespace

static void* connect_no_gvl(void* data) {
    auto* a = static_cast<ConnectNoGVL*>(data);
    try { *a->out = std::make_unique<Client>(*a->opts); }
    catch (...) { a->err = std::current_exception(); }
    return nullptr;
}

static void* reset_no_gvl(void* data) {
    auto* a = static_cast<ResetNoGVL*>(data);
    a->ran = true;
    try { a->client->ResetConnection(); } catch (...) { a->err = std::current_exception(); }
    return nullptr;
}

// ResetConnection() opens a fresh socket and re-handshakes, so it blocks on the
// network exactly like a query does. Every error path calls it, which is when
// the server is least likely to answer promptly - the worst moment to be
// holding the GVL. No unblock function: there is no in-flight query to cancel,
// and the half-built connection is this thread's.
//
// _gvl2, not the ordinary one: every caller is already reporting some other
// error, and the ordinary variant checks pending interrupts as it retakes the
// GVL and can longjmp out. That would jump between an rb_protect tag and the
// rb_jump_tag meant to re-raise it, or out of the active catch handler in
// insert_block, and would lose the error the caller came here to report.
//
// _gvl2 declines to run `func` at all when an interrupt is already pending,
// though, so the reset is not guaranteed - and one caller needs it to happen:
// the `break` out of query_each keeps its client, on the understanding that
// the reset here left it clean (see Pool#discard_unless_clean). Falling back
// to the plain call covers that. Holding the GVL for a reconnect is the lesser
// evil against handing back a connection with a reply still draining into it.
// Failures stay swallowed either way: the pool discards on every other path.
static void reset_connection_no_gvl(Client* client) {
    if (!client) return;
    ResetNoGVL args{client, nullptr, false};
    rb_thread_call_without_gvl2(reset_no_gvl, &args, nullptr, nullptr);
    if (!args.ran) { try { client->ResetConnection(); } catch (...) {} }
}


// ------------------------------------------------------------------
// TLS options (secure: / ssl:)
// ------------------------------------------------------------------

#ifdef CHN_WITH_OPENSSL
static int tls_version_from(VALUE v) {
    std::string s;
    if (SYMBOL_P(v)) s = rb_id2name(SYM2ID(v));
    else if (RB_TYPE_P(v, T_STRING)) s = StringValueCStr(v);
    else if (FIXNUM_P(v)) s = std::to_string(NUM2INT(v));
    // accept "1.2", "1.3", "tls1_2", "TLSv1.3", :tls1_3
    std::string digits;
    for (char ch : s) if (ch >= '0' && ch <= '9') digits += ch;
    if (digits == "12") return TLS1_2_VERSION;
    if (digits == "13") return TLS1_3_VERSION;
    rb_raise(rb_eArgError,
             "clickhouse-native: unsupported ssl[:min_tls] %s (expected \"1.2\" or \"1.3\")",
             s.c_str());
    return 0;
}

static void ssl_hash_lookup_strings(VALUE h, const char* key, std::vector<std::string>* out) {
    VALUE v = rb_hash_lookup2(h, ID2SYM(rb_intern(key)), Qnil);
    if (NIL_P(v)) return;
    if (RB_TYPE_P(v, T_ARRAY)) {
        for (long i = 0; i < RARRAY_LEN(v); i++) {
            VALUE e = rb_ary_entry(v, i);
            out->push_back(std::string(StringValueCStr(e)));
        }
    } else {
        out->push_back(std::string(StringValueCStr(v)));
    }
}

static ClientOptions::SSLOptions build_ssl_options(VALUE ssl_in) {
    ClientOptions::SSLOptions so;
    if (NIL_P(ssl_in)) return so;
    Check_Type(ssl_in, T_HASH);

    // Accept String and Symbol keys alike (config files give strings). Every
    // lookup below is by Symbol, so normalise once here.
    VALUE ssl = rb_hash_new();
    {
        VALUE pairs = rb_funcall(ssl_in, rb_intern("to_a"), 0);
        for (long i = 0; i < RARRAY_LEN(pairs); i++) {
            VALUE pair = rb_ary_entry(pairs, i);
            VALUE k = rb_ary_entry(pair, 0);
            if (SYMBOL_P(k)) {
                rb_hash_aset(ssl, k, rb_ary_entry(pair, 1));
            } else if (RB_TYPE_P(k, T_STRING)) {
                rb_hash_aset(ssl, ID2SYM(rb_intern_str(k)), rb_ary_entry(pair, 1));
            } else {
                rb_raise(rb_eArgError, "clickhouse-native: ssl option keys must be Symbols or Strings");
            }
        }
    }

    static const char* known[] = {"ca_file", "ca_path", "verify", "sni", "min_tls",
                                  "use_default_ca", nullptr};
    VALUE keys = rb_funcall(ssl, rb_intern("keys"), 0);
    for (long i = 0; i < RARRAY_LEN(keys); i++) {
        VALUE k = rb_ary_entry(keys, i);
        std::string name = SYMBOL_P(k) ? rb_id2name(SYM2ID(k)) : StringValueCStr(k);
        bool ok = false;
        for (const char** p = known; *p; ++p) if (name == *p) ok = true;
        if (!ok) {
            rb_raise(rb_eArgError,
                     "clickhouse-native: unknown ssl option %s (known: ca_file, ca_path, verify, "
                     "sni, min_tls, use_default_ca)", name.c_str());
        }
    }

    std::vector<std::string> files;
    ssl_hash_lookup_strings(ssl, "ca_file", &files);
    if (!files.empty()) so.SetPathToCAFiles(files);

    std::vector<std::string> dir;
    ssl_hash_lookup_strings(ssl, "ca_path", &dir);
    if (!dir.empty()) so.SetPathToCADirectory(dir.front());

    so.SetSkipVerification(!kwarg_bool_or_default(ssl, "verify", true));
    so.SetUseSNI(kwarg_bool_or_default(ssl, "sni", true));
    so.SetUseDefaultCALocations(kwarg_bool_or_default(ssl, "use_default_ca", true));

    VALUE min_tls = rb_hash_lookup2(ssl, ID2SYM(rb_intern("min_tls")), Qnil);
    if (!NIL_P(min_tls)) so.SetMinProtocolVersion(tls_version_from(min_tls));
    return so;
}
#endif

// Client.new(host:, port:, database:, user:, password:, secure:, ssl:)
static VALUE ch_client_initialize(int argc, VALUE* argv, VALUE self) {
    VALUE kwargs = Qnil;
    rb_scan_args(argc, argv, "0:", &kwargs);
    if (NIL_P(kwargs)) kwargs = rb_hash_new();

    // TLS. `ssl:` alone implies secure; an explicit `secure: false` together
    // with `ssl:` is a contradiction, so reject it rather than silently going
    // plaintext. Port defaults to 9440 (the native TLS port) when secure.
    VALUE ssl_opt = rb_hash_lookup2(kwargs, ID2SYM(rb_intern("ssl")), Qnil);
    if (ssl_opt == Qfalse) ssl_opt = Qnil;  // `ssl: false` means no ssl options, not "TLS on"
    VALUE secure_opt = rb_hash_lookup2(kwargs, ID2SYM(rb_intern("secure")), Qundef);
    bool secure = (secure_opt == Qundef || NIL_P(secure_opt)) ? !NIL_P(ssl_opt) : RTEST(secure_opt);
    if (!secure && !NIL_P(ssl_opt)) {
        rb_raise(rb_eArgError, "clickhouse-native: ssl: options given together with secure: false");
    }
#ifndef CHN_WITH_OPENSSL
    if (secure) {
        rb_raise(err_tls_unavailable,
                 "clickhouse-native was built without OpenSSL, so secure: true / ssl: cannot be "
                 "used. Reinstall the gem with CLICKHOUSE_NATIVE_WITH_OPENSSL=1 (needs libssl-dev) "
                 "or `gem install clickhouse-native -- --with-openssl`.");
    }
#endif

    std::string host = kwarg_str(kwargs, "host", "localhost");
    uint16_t port = kwarg_uint16(kwargs, "port", secure ? 9440 : 9000);
    std::string database = kwarg_str(kwargs, "database", "default");
    std::string user = kwarg_str(kwargs, "user", "default");
    std::string password = kwarg_str(kwargs, "password", "");
    CompressionMethod compression = kwarg_compression(kwargs);

    // Connection-resilience defaults. Long-lived pooled connections get
    // silently closed by the server (idle_connection_timeout) or an LB, so
    // the next use of a checked-out client would otherwise hit recv()==0 and
    // raise ConnectionError("closed: ..."). ping_before_query makes the driver
    // ping first and transparently reconnect on a dead socket; tcp_keepalive
    // keeps idle sockets healthy at the OS level. retry_timeout is the backoff
    // before each reconnect attempt — kept low (1s) since a pooled reconnect
    // to a live server should be quick and we don't want to stall queries.
    bool ping_before_query = kwarg_bool(kwargs, "ping_before_query", true);
    bool tcp_keepalive = kwarg_bool(kwargs, "tcp_keepalive", true);
    unsigned int retry_timeout = kwarg_uint(kwargs, "retry_timeout", 1);

    CHClient* c = as_client(self);

    VALUE settings = rb_hash_lookup2(kwargs, ID2SYM(rb_intern("settings")), Qnil);
    if (!NIL_P(settings)) {
        Check_Type(settings, T_HASH);
        rb_hash_foreach(settings, collect_setting_cb,
                        reinterpret_cast<VALUE>(&c->default_settings));
    }

    {
        ClientOptions opts;
        opts.SetHost(host).SetPort(port)
            .SetDefaultDatabase(database).SetUser(user).SetPassword(password)
            .SetCompressionMethod(compression)
            .SetPingBeforeQuery(ping_before_query)
            .TcpKeepAlive(tcp_keepalive)
            .SetRetryTimeout(std::chrono::seconds(retry_timeout));
#ifdef CHN_WITH_OPENSSL
        if (secure) {
            // Built outside the try: it may rb_raise (ArgumentError), which
            // must not unwind through a C++ handler.
            ClientOptions::SSLOptions ssl_options = build_ssl_options(ssl_opt);
            try { opts.SetSSLOptions(ssl_options); }
            catch (const std::exception& e) { raise_mapped_ex(e); }
        }
#endif
        // The constructor connects and handshakes, and retries for
        // SetRetryTimeout seconds against an unreachable host - long enough to
        // freeze every other thread if it ran under the GVL. No unblock
        // function: there is no in-flight query to cancel, and the socket being
        // built belongs to this thread.
        ConnectNoGVL args{&opts, &c->client, nullptr};
        rb_thread_call_without_gvl(connect_no_gvl, &args, nullptr, nullptr);
        if (args.err) {
            try { std::rethrow_exception(args.err); }
            catch (const std::exception& e) { raise_mapped_ex(e); }
        }
    }

    rb_ivar_set(self, rb_intern("@host"), rb_utf8_str_new(host.data(), host.size()));
    rb_ivar_set(self, rb_intern("@port"), UINT2NUM(port));
    rb_ivar_set(self, rb_intern("@secure"), secure ? Qtrue : Qfalse);
    rb_ivar_set(self, rb_intern("@database"), rb_utf8_str_new(database.data(), database.size()));
    rb_ivar_set(self, rb_intern("@ping_before_query"), ping_before_query ? Qtrue : Qfalse);
    rb_ivar_set(self, rb_intern("@tcp_keepalive"), tcp_keepalive ? Qtrue : Qfalse);
    rb_ivar_set(self, rb_intern("@retry_timeout"), UINT2NUM(retry_timeout));

    VALUE logger = rb_hash_lookup2(kwargs, ID2SYM(rb_intern("logger")), Qnil);
    rb_ivar_set(self, rb_intern("@logger"), logger);
    return self;
}

// ------------------------------------------------------------------
// GVL-released execute()
// ------------------------------------------------------------------

namespace {
struct ExecuteNoGVL {
    Client* client;
    const Query* query;
    std::exception_ptr err;
    bool cancelled;
};
}  // namespace

static void* execute_no_gvl(void* data) {
    auto* a = static_cast<ExecuteNoGVL*>(data);
    try {
        a->client->Execute(*a->query);
    } catch (...) {
        a->err = std::current_exception();
    }
    return nullptr;
}

// Unblock functions run on the *interrupting* thread while the blocked thread
// is still inside Client::Execute(). CancelInFlight() only shuts the socket
// down; ResetConnection() would free the very streams that thread is reading
// (Thread#kill from Parallel.in_threads, Timeout, Sidekiq shutdown), which
// reads back as a garbage packet type and then segfaults. The blocked call
// returns EOF, raises, and the pool discards the client.
static void execute_unblock(void* data) {
    auto* a = static_cast<ExecuteNoGVL*>(data);
    a->cancelled = true;
    try { a->client->CancelInFlight(); } catch (...) {}
}

static VALUE ch_client_execute(int argc, VALUE* argv, VALUE self) {
    VALUE rb_sql, kwargs = Qnil;
    rb_scan_args(argc, argv, "1:", &rb_sql, &kwargs);
    Check_Type(rb_sql, T_STRING);
    CHClient* c = as_client(self);
    if (!c->client) rb_raise(err_connection, "clickhouse-native: client is closed");

    Query q(std::string(RSTRING_PTR(rb_sql), RSTRING_LEN(rb_sql)));
    apply_default_settings(q, c);
    apply_settings(q, kwargs);

    ExecuteNoGVL args{c->client.get(), &q, nullptr, false};
    rb_thread_call_without_gvl(execute_no_gvl, &args, execute_unblock, &args);
    if (args.err) {
        // clickhouse-cpp may leave the read stream partially consumed when the
        // server exception or an unsupported-type error is thrown mid-block.
        // Reset so the next call on this Client starts from a clean protocol.
        // Not after a cancel: that socket is already shut down and the caller
        // discards the client, so the connect+handshake buys nothing. A
        // Thread#kill or Timeout never gets here at all — step 5 of
        // rb_thread_call_without_gvl delivers the interrupt before it returns —
        // so this covers what is left: an unblock function that fires without a
        // longjmp behind it, from a trap handler that does not raise or an
        // interrupt Thread.handle_interrupt has deferred.
        if (!args.cancelled) reset_connection_no_gvl(c->client.get());
        try { std::rethrow_exception(args.err); }
        catch (const std::exception& e) { raise_mapped_ex(e); }
    }
    return Qnil;
}

// ------------------------------------------------------------------
// query() / query_value() — buffer the result, releasing the GVL while the
// server streams. The data callback is the only part that needs Ruby, so it
// takes the GVL back per block (as query_each does) rather than the whole
// call holding it: a multi-second read otherwise stops every other thread in
// the process, which starves timers and lock heartbeats.
// ------------------------------------------------------------------

namespace {
struct CollectState {
    VALUE rows;              // Qnil for query_value, which keeps `out` instead
    VALUE out;
    bool first_only;
    bool seen;
    std::vector<ID> col_ids;
    int exc_tag;
    std::exception_ptr cpp_err;
    bool aborted;
};

struct CollectBlockArgs {
    const Block* block;
    CollectState* state;
};

struct QueryNoGVL {
    Client* client;
    const Query* query;
    CollectState* state;
    std::exception_ptr err;
    bool cancelled;
};
}  // namespace

// The decode throw is caught here, inside the frame rb_protect calls, so it
// never unwinds through rb_protect itself - doing that walks a setjmp frame
// whose epilogue never runs and takes the interpreter down. Carried out via
// state instead; run_buffered_query rethrows it after the no-GVL region.
static VALUE collect_rows_body(VALUE arg) {
    auto* args = reinterpret_cast<CollectBlockArgs*>(arg);
    const Block& block = *args->block;
    auto* state = args->state;

    try {
        size_t ncols = block.GetColumnCount();
        size_t nrows = block.GetRowCount();
        if (nrows == 0 || ncols == 0) return Qnil;

        if (state->first_only) {
            if (!state->seen) {
                state->out = value_at(block[0], 0, block.GetColumnType(0));
                state->seen = true;
            }
            return Qnil;
        }

        if (state->col_ids.empty()) {
            state->col_ids.reserve(ncols);
            for (size_t i = 0; i < ncols; i++) {
                const std::string& name = block.GetColumnName(i);
                state->col_ids.push_back(rb_intern2(name.data(), name.size()));
            }
        }
        for (size_t r = 0; r < nrows; r++) {
            VALUE h = rb_hash_new();
            for (size_t cc = 0; cc < ncols; cc++) {
                rb_hash_aset(h, ID2SYM(state->col_ids[cc]),
                             value_at(block[cc], r, block.GetColumnType(cc)));
            }
            rb_ary_push(state->rows, h);
        }
    } catch (...) {
        state->cpp_err = std::current_exception();
        state->aborted = true;
    }
    return Qnil;
}

static void* with_gvl_collect(void* data) {
    auto* args = static_cast<CollectBlockArgs*>(data);
    int tag = 0;
    rb_protect(collect_rows_body, reinterpret_cast<VALUE>(args), &tag);
    if (tag != 0) {
        args->state->exc_tag = tag;
        args->state->aborted = true;
    }
    return nullptr;
}

static void* query_no_gvl(void* data) {
    auto* a = static_cast<QueryNoGVL*>(data);
    try {
        a->client->Execute(*a->query);
    } catch (...) {
        a->err = std::current_exception();
    }
    return nullptr;
}

// See execute_unblock: cancel the in-flight query, never tear the streams down
// from another thread.
static void query_unblock(void* data) {
    auto* a = static_cast<QueryNoGVL*>(data);
    a->state->aborted = true;
    a->cancelled = true;
    try { a->client->CancelInFlight(); } catch (...) {}
}

static VALUE run_buffered_query(VALUE self, int argc, VALUE* argv, bool first_only) {
    VALUE rb_sql, kwargs = Qnil;
    rb_scan_args(argc, argv, "1:", &rb_sql, &kwargs);
    Check_Type(rb_sql, T_STRING);
    CHClient* c = as_client(self);
    if (!c->client) rb_raise(err_connection, "clickhouse-native: client is closed");

    // `state` lives on this thread's machine stack, and that is what marks
    // state.rows and state.out while the GVL is dropped below: the GC scans the
    // stack conservatively, and the context saved at the release covers the
    // no-GVL window. Moving CollectState off the stack would remove the only
    // thing keeping the result alive.
    CollectState state{first_only ? Qnil : rb_ary_new(), Qnil,
                       first_only, false, {}, 0, nullptr, false};
    Query q(std::string(RSTRING_PTR(rb_sql), RSTRING_LEN(rb_sql)));
    apply_default_settings(q, c);
    apply_read_settings(q, kwargs);
    q.OnDataCancelable([&state](const Block& block) -> bool {
        if (state.aborted) return false;
        // query_value keeps reading to leave the connection clean, but has
        // nothing left to do once it holds its cell - taking the GVL per block
        // to discard it costs a round trip each time on a large result.
        if (state.first_only && state.seen) return true;
        CollectBlockArgs ca{&block, &state};
        rb_thread_call_with_gvl(with_gvl_collect, &ca);
        return !state.aborted;
    });
    QueryNoGVL args{c->client.get(), &q, &state, nullptr, false};

    rb_thread_call_without_gvl(query_no_gvl, &args, query_unblock, &args);

    // A decode throw caught in the data callback is the real error; the read
    // that follows it only reports the abort, so this is checked first.
    if (state.cpp_err) {
        reset_connection_no_gvl(c->client.get());
        try { std::rethrow_exception(state.cpp_err); }
        catch (const std::exception& e) { raise_mapped_ex(e); }
    }
    if (args.err) {
        if (!args.cancelled) reset_connection_no_gvl(c->client.get());
        if (state.exc_tag) rb_jump_tag(state.exc_tag);
        try { std::rethrow_exception(args.err); }
        catch (const std::exception& e) { raise_mapped_ex(e); }
    }
    if (state.exc_tag) {
        reset_connection_no_gvl(c->client.get());
        rb_jump_tag(state.exc_tag);
    }

    return first_only ? state.out : state.rows;
}

static VALUE ch_client_query(int argc, VALUE* argv, VALUE self) {
    return run_buffered_query(self, argc, argv, false);
}

static VALUE ch_client_query_value(int argc, VALUE* argv, VALUE self) {
    return run_buffered_query(self, argc, argv, true);
}

// ------------------------------------------------------------------
// insert_block(table, [[name, type], ...], [[v, v, ...], ...])
// ------------------------------------------------------------------

namespace {
struct InsertNoGVL {
    Client* client;
    const std::string* table;
    const Block* block;
    const std::vector<std::pair<std::string, std::string>>* settings;
    std::exception_ptr err;
    bool cancelled;
};
}  // namespace

static void* insert_no_gvl(void* data) {
    auto* a = static_cast<InsertNoGVL*>(data);
    try {
        a->client->Insert(*a->table, *a->block, *a->settings);
    } catch (...) {
        a->err = std::current_exception();
    }
    return nullptr;
}

static void insert_unblock(void* data) {
    auto* a = static_cast<InsertNoGVL*>(data);
    a->cancelled = true;
    try { a->client->CancelInFlight(); } catch (...) {}
}

static VALUE ch_client_insert_block(VALUE self, VALUE rb_table, VALUE rb_columns, VALUE rb_rows) {
    Check_Type(rb_table, T_STRING);
    Check_Type(rb_columns, T_ARRAY);
    Check_Type(rb_rows, T_ARRAY);
    CHClient* c = as_client(self);
    if (!c->client) rb_raise(err_connection, "clickhouse-native: client is closed");

    long ncols = RARRAY_LEN(rb_columns);
    long nrows = RARRAY_LEN(rb_rows);
    if (ncols == 0) rb_raise(err_encoder, "clickhouse-native: insert requires at least one column");

    try {
        std::string table(RSTRING_PTR(rb_table), RSTRING_LEN(rb_table));
        std::vector<std::string> names;
        std::vector<ColumnRef> cols;
        names.reserve(ncols);
        cols.reserve(ncols);
        for (long i = 0; i < ncols; i++) {
            VALUE pair = rb_ary_entry(rb_columns, i);
            Check_Type(pair, T_ARRAY);
            VALUE rb_name = rb_ary_entry(pair, 0);
            VALUE rb_type = rb_ary_entry(pair, 1);
            StringValue(rb_name);
            StringValue(rb_type);
            names.emplace_back(RSTRING_PTR(rb_name), RSTRING_LEN(rb_name));
            std::string type_str(RSTRING_PTR(rb_type), RSTRING_LEN(rb_type));
            auto ch_col = CreateColumnByType(type_str);
            if (!ch_col) {
                throw chn::EncoderFailure("unknown column type " + type_str + " for " + names.back());
            }
            ch_col->Reserve(static_cast<size_t>(nrows));
            cols.push_back(ch_col);
        }

        for (long r = 0; r < nrows; r++) {
            VALUE row = rb_ary_entry(rb_rows, r);
            Check_Type(row, T_ARRAY);
            if (RARRAY_LEN(row) != ncols) {
                char msg[96];
                std::snprintf(msg, sizeof(msg),
                    "row %ld has %ld values, expected %ld",
                    r, static_cast<long>(RARRAY_LEN(row)), ncols);
                throw chn::EncoderFailure(msg);
            }
            for (long cc = 0; cc < ncols; cc++) {
                append_value(cols[cc], rb_ary_entry(row, cc));
            }
        }

        Block block;
        for (long i = 0; i < ncols; i++) {
            block.AppendColumn(names[i], cols[i]);
        }

        InsertNoGVL args{c->client.get(), &table, &block, &c->default_settings, nullptr, false};
        rb_thread_call_without_gvl(insert_no_gvl, &args, insert_unblock, &args);
        if (args.err) {
            if (!args.cancelled) reset_connection_no_gvl(c->client.get());
            try { std::rethrow_exception(args.err); }
            catch (const std::exception& e) { raise_mapped_ex(e); }
        }
    } catch (const std::exception& e) {
        reset_connection_no_gvl(c->client.get());
        raise_mapped_ex(e);
    }
    return LONG2NUM(nrows);
}

// ------------------------------------------------------------------
// query_each(sql) { |row_hash| ... }
// ------------------------------------------------------------------

namespace {
struct QueryEachState {
    VALUE user_proc;
    std::vector<ID> col_ids;
    int exc_tag;
    std::exception_ptr cpp_err;
    bool aborted;
};

struct YieldBlockArgs {
    const Block* block;
    QueryEachState* state;
};

struct QueryEachNoGVL {
    Client* client;
    const Query* query;
    QueryEachState* state;
    std::exception_ptr err;
    bool cancelled;
};
}  // namespace

// See collect_rows_body: the decode throw is caught inside this frame so it
// never unwinds through rb_protect.
static VALUE yield_rows_body(VALUE arg) {
    auto* args = reinterpret_cast<YieldBlockArgs*>(arg);
    const Block& block = *args->block;
    auto* state = args->state;

    try {
        size_t ncols = block.GetColumnCount();
        size_t nrows = block.GetRowCount();
        if (nrows == 0) return Qnil;
        if (state->col_ids.empty() && ncols > 0) {
            state->col_ids.reserve(ncols);
            for (size_t i = 0; i < ncols; i++) {
                const std::string& name = block.GetColumnName(i);
                state->col_ids.push_back(rb_intern2(name.data(), name.size()));
            }
        }
        for (size_t r = 0; r < nrows; r++) {
            VALUE h = rb_hash_new();
            for (size_t cc = 0; cc < ncols; cc++) {
                rb_hash_aset(h, ID2SYM(state->col_ids[cc]),
                             value_at(block[cc], r, block.GetColumnType(cc)));
            }
            rb_funcall(state->user_proc, rb_intern("call"), 1, h);
        }
    } catch (...) {
        state->cpp_err = std::current_exception();
        state->aborted = true;
    }
    return Qnil;
}

static void* with_gvl_yield(void* data) {
    auto* args = static_cast<YieldBlockArgs*>(data);
    int tag = 0;
    rb_protect(yield_rows_body, reinterpret_cast<VALUE>(args), &tag);
    if (tag != 0) {
        args->state->exc_tag = tag;
        args->state->aborted = true;
    }
    return nullptr;
}

static void* query_each_no_gvl(void* data) {
    auto* a = static_cast<QueryEachNoGVL*>(data);
    try {
        a->client->Execute(*a->query);
    } catch (...) {
        a->err = std::current_exception();
    }
    return nullptr;
}

static void query_each_unblock(void* data) {
    auto* a = static_cast<QueryEachNoGVL*>(data);
    a->state->aborted = true;
    a->cancelled = true;
    try { a->client->CancelInFlight(); } catch (...) {}
}

static VALUE ch_client_query_each(int argc, VALUE* argv, VALUE self) {
    rb_need_block();
    VALUE rb_sql, kwargs = Qnil;
    rb_scan_args(argc, argv, "1:", &rb_sql, &kwargs);
    Check_Type(rb_sql, T_STRING);
    CHClient* c = as_client(self);
    if (!c->client) rb_raise(err_connection, "clickhouse-native: client is closed");

    QueryEachState state{rb_block_proc(), {}, 0, nullptr, false};
    Query q(std::string(RSTRING_PTR(rb_sql), RSTRING_LEN(rb_sql)));
    apply_default_settings(q, c);
    apply_read_settings(q, kwargs);
    q.OnDataCancelable([&state](const Block& block) -> bool {
        if (state.aborted) return false;
        YieldBlockArgs ya{&block, &state};
        rb_thread_call_with_gvl(with_gvl_yield, &ya);
        return !state.aborted;
    });
    QueryEachNoGVL args{c->client.get(), &q, &state, nullptr, false};

    rb_thread_call_without_gvl(query_each_no_gvl, &args, query_each_unblock, &args);

    // A decode throw caught in the data callback is the real error; the read
    // that follows it only reports the abort, so this is checked first.
    if (state.cpp_err) {
        reset_connection_no_gvl(c->client.get());
        try { std::rethrow_exception(state.cpp_err); }
        catch (const std::exception& e) { raise_mapped_ex(e); }
    }
    if (args.err) {
        if (!args.cancelled) reset_connection_no_gvl(c->client.get());
        if (state.exc_tag) rb_jump_tag(state.exc_tag);
        try { std::rethrow_exception(args.err); }
        catch (const std::exception& e) { raise_mapped_ex(e); }
    }
    if (state.exc_tag) {
        reset_connection_no_gvl(c->client.get());
        rb_jump_tag(state.exc_tag);
    }
    return self;
}

// ------------------------------------------------------------------
// ping / server_version / reset_connection / close
// ------------------------------------------------------------------

namespace {
struct PingNoGVL {
    Client* client;
    std::exception_ptr err;
};
}  // namespace

static void* ping_no_gvl(void* data) {
    auto* a = static_cast<PingNoGVL*>(data);
    try { a->client->Ping(); } catch (...) { a->err = std::current_exception(); }
    return nullptr;
}

static VALUE ch_client_ping(VALUE self) {
    CHClient* c = as_client(self);
    if (!c->client) rb_raise(err_connection, "clickhouse-native: client is closed");
    PingNoGVL args{c->client.get(), nullptr};
    rb_thread_call_without_gvl(ping_no_gvl, &args, nullptr, nullptr);
    if (args.err) {
        try { std::rethrow_exception(args.err); }
        catch (const std::exception& e) { raise_mapped_ex(e); }
    }
    return Qtrue;
}

static VALUE ch_client_server_version(VALUE self) {
    CHClient* c = as_client(self);
    if (!c->client) rb_raise(err_connection, "clickhouse-native: client is closed");
    try {
        const ServerInfo& info = c->client->GetServerInfo();
        char buf[64];
        int n = snprintf(buf, sizeof(buf), "%llu.%llu.%llu",
                         static_cast<unsigned long long>(info.version_major),
                         static_cast<unsigned long long>(info.version_minor),
                         static_cast<unsigned long long>(info.version_patch));
        return rb_utf8_str_new(buf, n);
    } catch (const std::exception& e) {
        raise_mapped_ex(e);
    }
    return Qnil;
}

static VALUE ch_client_reset_connection(VALUE self) {
    CHClient* c = as_client(self);
    if (!c->client) return Qnil;
    reset_connection_no_gvl(c->client.get());
    return Qtrue;
}

static VALUE ch_client_close(VALUE self) {
    CHClient* c = as_client(self);
    c->client.reset();
    return Qnil;
}

// ------------------------------------------------------------------
// Init
// ------------------------------------------------------------------

extern "C" void Init_clickhouse_native(void) {
    rb_mClickhouseNative = rb_define_module("ClickhouseNative");

    err_base        = rb_const_get(rb_mClickhouseNative, rb_intern("Error"));
    err_connection  = rb_const_get(rb_mClickhouseNative, rb_intern("ConnectionError"));
    err_timeout     = rb_const_get(rb_mClickhouseNative, rb_intern("TimeoutError"));
    err_protocol    = rb_const_get(rb_mClickhouseNative, rb_intern("ProtocolError"));
    err_server      = rb_const_get(rb_mClickhouseNative, rb_intern("ServerError"));
    err_encoder     = rb_const_get(rb_mClickhouseNative, rb_intern("EncoderError"));
    err_decoder     = rb_const_get(rb_mClickhouseNative, rb_intern("DecoderError"));
    err_unsupported = rb_const_get(rb_mClickhouseNative, rb_intern("UnsupportedTypeError"));
    err_tls = rb_const_get(rb_mClickhouseNative, rb_intern("TLSError"));
    err_tls_unavailable = rb_const_get(rb_mClickhouseNative, rb_intern("TLSUnavailableError"));
    rb_global_variable(&err_tls);
    rb_global_variable(&err_tls_unavailable);
#ifdef CHN_WITH_OPENSSL
    rb_define_const(rb_mClickhouseNative, "OPENSSL", Qtrue);
    rb_define_const(rb_mClickhouseNative, "OPENSSL_VERSION",
                    rb_obj_freeze(rb_utf8_str_new_cstr(OpenSSL_version(OPENSSL_VERSION))));
#else
    rb_define_const(rb_mClickhouseNative, "OPENSSL", Qfalse);
    rb_define_const(rb_mClickhouseNative, "OPENSSL_VERSION", Qnil);
#endif
    rb_global_variable(&err_base);
    rb_global_variable(&err_connection);
    rb_global_variable(&err_timeout);
    rb_global_variable(&err_protocol);
    rb_global_variable(&err_server);
    rb_global_variable(&err_encoder);
    rb_global_variable(&err_decoder);
    rb_global_variable(&err_unsupported);

    rb_cClient = rb_define_class_under(rb_mClickhouseNative, "Client", rb_cObject);
    rb_global_variable(&rb_cClient);
    rb_define_alloc_func(rb_cClient, ch_client_alloc);
    rb_define_method(rb_cClient, "initialize",
        reinterpret_cast<VALUE (*)(ANYARGS)>(ch_client_initialize), -1);
    rb_define_method(rb_cClient, "execute",
        reinterpret_cast<VALUE (*)(ANYARGS)>(ch_client_execute), -1);
    rb_define_method(rb_cClient, "query",
        reinterpret_cast<VALUE (*)(ANYARGS)>(ch_client_query), -1);
    rb_define_method(rb_cClient, "query_value",
        reinterpret_cast<VALUE (*)(ANYARGS)>(ch_client_query_value), -1);
    rb_define_method(rb_cClient, "query_each",
        reinterpret_cast<VALUE (*)(ANYARGS)>(ch_client_query_each), -1);
    rb_define_method(rb_cClient, "insert_block",
        reinterpret_cast<VALUE (*)(ANYARGS)>(ch_client_insert_block), 3);
    rb_define_method(rb_cClient, "ping",
        reinterpret_cast<VALUE (*)(ANYARGS)>(ch_client_ping), 0);
    rb_define_method(rb_cClient, "server_version",
        reinterpret_cast<VALUE (*)(ANYARGS)>(ch_client_server_version), 0);
    rb_define_method(rb_cClient, "reset_connection",
        reinterpret_cast<VALUE (*)(ANYARGS)>(ch_client_reset_connection), 0);
    rb_define_method(rb_cClient, "close",
        reinterpret_cast<VALUE (*)(ANYARGS)>(ch_client_close), 0);
}
