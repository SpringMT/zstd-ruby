#include <common.h>

extern VALUE rb_mZstd;

static VALUE zstdVersion(VALUE self)
{
  unsigned version = ZSTD_versionNumber();
  return INT2NUM(version);
}

struct compress_args {
  ZSTD_CCtx* ctx;
  VALUE input_value;
  VALUE kwargs;
};

static VALUE compress_body(VALUE arg)
{
  struct compress_args* args = (struct compress_args*)arg;
  set_compress_params(args->ctx, args->kwargs);

  char* input_data = RSTRING_PTR(args->input_value);
  size_t input_size = RSTRING_LEN(args->input_value);

  size_t max_compressed_size = ZSTD_compressBound(input_size);
  VALUE output = rb_str_new(NULL, max_compressed_size);
  char* output_data = RSTRING_PTR(output);

  size_t const ret = zstd_compress(args->ctx, output_data, max_compressed_size, input_data, input_size, false);
  if (ZSTD_isError(ret)) {
    rb_raise(rb_eRuntimeError, "compress error error code: %s", ZSTD_getErrorName(ret));
  }
  rb_str_resize(output, ret);

  return output;
}

static VALUE compress_ensure(VALUE arg)
{
  ZSTD_freeCCtx(((struct compress_args*)arg)->ctx);
  return Qnil;
}

static VALUE rb_compress(int argc, VALUE *argv, VALUE self)
{
  VALUE input_value;
  VALUE kwargs;
  rb_scan_args(argc, argv, "10:", &input_value, &kwargs);

  StringValue(input_value);

  ZSTD_CCtx* const ctx = ZSTD_createCCtx();
  if (ctx == NULL) {
    rb_raise(rb_eRuntimeError, "%s", "ZSTD_createCCtx error");
  }

  /* The body can raise -- a bad keyword, or an interrupt delivered when
     zstd_compress reacquires the GVL -- so the context is freed under ensure. */
  struct compress_args args = { ctx, input_value, kwargs };
  VALUE output = rb_ensure(compress_body, (VALUE)&args, compress_ensure, (VALUE)&args);
  RB_GC_GUARD(input_value);
  return output;
}

struct decode_frame {
  ZSTD_DCtx* dctx;
  char* buf;
  size_t cap;
  ZSTD_inBuffer in;
  VALUE out;
};

static VALUE decode_frame_body(VALUE arg) {
  struct decode_frame* st = (struct decode_frame*)arg;

  for (;;) {
    ZSTD_outBuffer o = (ZSTD_outBuffer){ st->buf, st->cap, 0 };
    size_t const in_pos_before = st->in.pos;
    size_t ret = zstd_stream_decompress(st->dctx, &o, &st->in, false);
    if (ZSTD_isError(ret)) {
      rb_raise(rb_eRuntimeError, "ZSTD_decompressStream failed: %s", ZSTD_getErrorName(ret));
    }
    if (o.pos) {
      rb_str_cat(st->out, st->buf, o.pos);
    }
    if (ret == 0) {
      break;
    }
    /* A non-zero return is a "need more input" hint, not an error, and libzstd's
       own noForwardProgress guard is bypassed by the early return it takes on a
       truncated frame header -- so the stall has to be detected here. */
    if (o.pos == 0 && st->in.pos == in_pos_before) {
      rb_raise(rb_eRuntimeError, "ZSTD_decompressStream failed: truncated or incomplete frame");
    }
  }
  return st->out;
}

static VALUE decode_frame_ensure(VALUE arg) {
  struct decode_frame* st = (struct decode_frame*)arg;
  xfree(st->buf);
  return Qnil;
}

static VALUE decode_one_frame(ZSTD_DCtx* dctx, const unsigned char* src, size_t size, VALUE kwargs, size_t* consumed) {
  ZSTD_DCtx_reset(dctx, ZSTD_reset_session_only);
  set_decompress_params(dctx, kwargs);

  struct decode_frame st;
  st.dctx = dctx;
  st.out = rb_str_buf_new(0);
  st.cap = ZSTD_DStreamOutSize();
  st.buf = ALLOC_N(char, st.cap);
  st.in = (ZSTD_inBuffer){ src, size, 0 };

  VALUE out = rb_ensure(decode_frame_body, (VALUE)&st, decode_frame_ensure, (VALUE)&st);
  if (consumed) {
    *consumed = st.in.pos;
  }
  return out;
}

struct decompress_scan {
  const unsigned char* in;
  size_t in_size;
  VALUE kwargs;
  ZSTD_DCtx* dctx;
};

static VALUE decompress_scan_body(VALUE arg)
{
  struct decompress_scan* st = (struct decompress_scan*)arg;
  const unsigned char *in = st->in;
  size_t in_size = st->in_size;

  size_t off = 0;
  const uint32_t ZSTD_MAGIC = 0xFD2FB528U;
  const uint32_t SKIP_LO    = 0x184D2A50U; /* ...5F */

  VALUE result = Qnil;

  while (off + 4 <= in_size) {
    uint32_t magic = (uint32_t)in[off]
                   | ((uint32_t)in[off+1] << 8)
                   | ((uint32_t)in[off+2] << 16)
                   | ((uint32_t)in[off+3] << 24);

    if ((magic & 0xFFFFFFF0U) == (SKIP_LO & 0xFFFFFFF0U)) {
      if (off + 8 > in_size) break;
      uint32_t skipLen = (uint32_t)in[off+4]
                       | ((uint32_t)in[off+5] << 8)
                       | ((uint32_t)in[off+6] << 16)
                       | ((uint32_t)in[off+7] << 24);
      size_t adv = (size_t)8 + (size_t)skipLen;
      if (off + adv > in_size) break;
      off += adv;
      continue;
    }

    if (magic == ZSTD_MAGIC) {
      if (st->dctx == NULL) {
        st->dctx = ZSTD_createDCtx();
        if (!st->dctx) {
          rb_raise(rb_eRuntimeError, "ZSTD_createDCtx failed");
        }
      }

      size_t consumed = 0;
      VALUE out = decode_one_frame(st->dctx, in + off, in_size - off, st->kwargs, &consumed);
      if (result == Qnil) {
        /* First frame becomes the accumulator, avoiding a copy of its
           (potentially large) output in the common single-frame case. */
        result = out;
      } else {
        rb_str_cat(result, RSTRING_PTR(out), RSTRING_LEN(out));
        RB_GC_GUARD(out);
      }

      if (consumed == 0) {
        /* Guard against a non-advancing frame to avoid an infinite loop. */
        break;
      }
      off += consumed;
      continue;
    }

    off += 1;
  }

  return result;
}

static VALUE decompress_scan_ensure(VALUE arg)
{
  struct decompress_scan* st = (struct decompress_scan*)arg;
  if (st->dctx != NULL) {
    ZSTD_freeDCtx(st->dctx);
  }
  return Qnil;
}

static VALUE rb_decompress(int argc, VALUE *argv, VALUE self)
{
  VALUE input_value, kwargs;
  rb_scan_args(argc, argv, "10:", &input_value, &kwargs);
  StringValue(input_value);

  struct decompress_scan st;
  st.in = (const unsigned char *)RSTRING_PTR(input_value);
  st.in_size = RSTRING_LEN(input_value);
  st.kwargs = kwargs;
  st.dctx = NULL;

  VALUE result = rb_ensure(decompress_scan_body, (VALUE)&st, decompress_scan_ensure, (VALUE)&st);

  RB_GC_GUARD(input_value);
  if (result == Qnil) {
    rb_raise(rb_eRuntimeError, "not a zstd frame (magic not found)");
  }
  return result;
}

static void free_cdict(void *dict)
{
  ZSTD_freeCDict(dict);
}

static size_t sizeof_cdict(const void *dict)
{
  return ZSTD_sizeof_CDict(dict);
}

static void free_ddict(void *dict)
{
  ZSTD_freeDDict(dict);
}

static size_t sizeof_ddict(const void *dict)
{
  return ZSTD_sizeof_DDict(dict);
}

static const rb_data_type_t cdict_type = {
  "Zstd::CDict",
  {0, free_cdict, sizeof_cdict,},
  0, 0, RUBY_TYPED_FREE_IMMEDIATELY | RUBY_TYPED_WB_PROTECTED
};

static const rb_data_type_t ddict_type = {
  "Zstd::DDict",
  {0, free_ddict, sizeof_ddict,},
  0, 0, RUBY_TYPED_FREE_IMMEDIATELY | RUBY_TYPED_WB_PROTECTED
};

static VALUE rb_cdict_alloc(VALUE self)
{
  ZSTD_CDict* cdict = NULL;
  return TypedData_Wrap_Struct(self, &cdict_type, cdict);
}

static VALUE rb_cdict_initialize(int argc, VALUE *argv, VALUE self)
{
  VALUE dict;
  VALUE compression_level_value;
  rb_scan_args(argc, argv, "11", &dict, &compression_level_value);
  int compression_level = convert_compression_level(compression_level_value);

  StringValue(dict);
  char* dict_buffer = RSTRING_PTR(dict);
  size_t dict_size = RSTRING_LEN(dict);

  ZSTD_CDict* const cdict = ZSTD_createCDict(dict_buffer, dict_size, compression_level);
  if (cdict == NULL) {
    rb_raise(rb_eRuntimeError, "%s", "ZSTD_createCDict failed");
  }

  DATA_PTR(self) = cdict;
  return self;
}

static VALUE rb_ddict_alloc(VALUE self)
{
  ZSTD_DDict* ddict = NULL;
  return TypedData_Wrap_Struct(self, &ddict_type, ddict);
}

static VALUE rb_ddict_initialize(VALUE self, VALUE dict)
{
  StringValue(dict);
  char* dict_buffer = RSTRING_PTR(dict);
  size_t dict_size = RSTRING_LEN(dict);

  ZSTD_DDict* const ddict = ZSTD_createDDict(dict_buffer, dict_size);
  if (ddict == NULL) {
    rb_raise(rb_eRuntimeError, "%s", "ZSTD_createDDict failed");
  }

  DATA_PTR(self) = ddict;
  return self;
}

static VALUE rb_prohibit_copy(VALUE self, VALUE obj)
{
  rb_raise(rb_eRuntimeError, "CDict cannot be duplicated");
}

void
zstd_ruby_init(void)
{
  rb_define_module_function(rb_mZstd, "zstd_version", zstdVersion, 0);
  rb_define_module_function(rb_mZstd, "compress", rb_compress, -1);
  rb_define_module_function(rb_mZstd, "decompress", rb_decompress, -1);

  rb_define_alloc_func(rb_cCDict, rb_cdict_alloc);
  rb_define_private_method(rb_cCDict, "initialize", rb_cdict_initialize, -1);
  rb_define_method(rb_cCDict, "initialize_copy", rb_prohibit_copy, 1);

  rb_define_alloc_func(rb_cDDict, rb_ddict_alloc);
  rb_define_private_method(rb_cDDict, "initialize", rb_ddict_initialize, 1);
  rb_define_method(rb_cDDict, "initialize_copy", rb_prohibit_copy, 1);
}
