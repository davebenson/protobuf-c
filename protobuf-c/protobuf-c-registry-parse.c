/*
 * Copyright (c) 2026, The protobuf-c authors.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 *     * Redistributions of source code must retain the above copyright
 *       notice, this list of conditions and the following disclaimer.
 *
 *     * Redistributions in binary form must reproduce the above copyright
 *       notice, this list of conditions and the following disclaimer in the
 *       documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
 * LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
 * POSSIBILITY OF SUCH DAMAGE.
 */

/*
 * The .proto parser of the registry (protobuf_c_registry_parse_proto_string).
 *
 * Four steps: the lexer and a recursive descent parser make a syntax tree
 * (everything in an arena; errors longjmp out, so nothing has to be freed one
 * by one); the names of types are resolved; descriptors are built, with a
 * memory layout for the messages that pack, unpack and init work with; and the
 * descriptors are added to the registry, which then owns the arena.
 */

#include <errno.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "protobuf-c-registry.h"
#include "protobuf-c-registry-internal.h"

#define MAX_NESTING 64
#define MAX_FIELD_NUMBER 536870911u
#define ARENA_CHUNK ((size_t) 16 << 10)
#define ALIGN_OF(type) offsetof(struct { char c; type t; }, t)

typedef ProtobufCRegistryErrorCode ErrorCode;

/* ------------------------------------------------------------------ */
/* the arena */

typedef struct Chunk Chunk;
struct Chunk {
	Chunk *next;
	size_t cap, used;
};

typedef struct {
	ProtobufCAllocator *a;
	Chunk *chunks;
} Arena;

static void *
arena_alloc(Arena *ar, size_t n)
{
	Chunk *c = ar->chunks;
	void *p;

	n = (n + 15) & ~(size_t) 15;
	if (n == 0)
		n = 16;
	if (c == NULL || c->cap - c->used < n) {
		size_t cap = n > ARENA_CHUNK ? n : ARENA_CHUNK;
		Chunk *nc = ar->a->alloc(ar->a->allocator_data, 32 + cap);

		if (nc == NULL)
			return NULL;
		nc->next = c;
		nc->cap = cap;
		nc->used = 0;
		ar->chunks = c = nc;
	}
	p = (char *) c + 32 + c->used;
	c->used += n;
	memset(p, 0, n);
	return p;
}

/* Frees the arena and everything in it. */
static void
arena_destroy(void *data)
{
	Arena *ar = data;
	ProtobufCAllocator *a = ar->a;
	Chunk *c = ar->chunks;

	while (c != NULL) {
		Chunk *next = c->next;

		a->free(a->allocator_data, c);
		c = next;
	}
	a->free(a->allocator_data, ar);
}

/* ------------------------------------------------------------------ */
/* tokens */

typedef struct {
	size_t off, line, col;
} Pos;

typedef enum { T_EOF, T_IDENT, T_INT, T_FLOAT, T_STRING, T_SYM } TokKind;

typedef struct {
	TokKind kind;
	Pos pos;
	size_t len;		/* of the text of the token */
	const char *text;	/* in the input; for T_IDENT, T_SYM */
	char sym;
	uint64_t ival;
	double fval;
	char *sval;		/* T_STRING: decoded, NUL terminated */
	size_t slen;
} Tok;

/* ------------------------------------------------------------------ */
/* the syntax tree */

typedef enum { L_IMPLICIT, L_OPTIONAL, L_REQUIRED, L_REPEATED } Label;

typedef enum { C_NONE, C_INT, C_FLOAT, C_STRING, C_IDENT, C_AGGREGATE } ConstKind;

typedef struct {
	ConstKind kind;
	Pos pos;
	int neg;
	uint64_t ival;		/* magnitude */
	double fval;
	char *sval;		/* a string, or an identifier */
	size_t slen;
} Const;

typedef struct Message Message;
typedef struct Enum Enum;
typedef struct Field Field;
typedef struct Oneof Oneof;

typedef struct Range {
	struct Range *next;
	Pos pos;
	int64_t lo, hi;
} Range;

typedef struct Name {
	struct Name *next;
	Pos pos;
	const char *name;
} Name;

struct Oneof {
	Oneof *next;
	Pos pos;
	const char *name;
	size_t n_fields;
	int placed;
	size_t case_off, union_off;
};

struct Field {
	Field *next;
	Message *owner;
	Pos pos_name, pos_type, pos_number;
	const char *name;
	uint32_t number;
	Label label;
	int is_scalar;			/* ptype is set: a scalar type was named */
	ProtobufCType ptype;
	const char *type_name;		/* if not scalar: as written */
	Oneof *oneof;
	int is_map;
	Message *map_entry;
	int packed_set, packed, deprecated;
	const char *json_name;
	int has_default;
	Const def;
	/* resolved */
	Message *rmsg;
	Enum *renum;
	const ProtobufCMessageDescriptor *xmsg;
	const ProtobufCEnumDescriptor *xenum;
	void *defptr;			/* the converted default */
	/* layout */
	size_t qoff, off;
};

struct Message {
	Message *next_all;
	Message *parent;
	Pos pos;
	const char *name;
	char *full_name;
	Field *fields, **fields_tail;
	size_t n_fields;
	Oneof *oneofs, **oneofs_tail;
	Range *reserved_ranges, **ranges_tail;
	Name *reserved_names, **names_tail;
	int is_map_entry;
	ProtobufCMessageDescriptor *desc;
};

typedef struct EnumValue {
	struct EnumValue *next;
	Pos pos;
	const char *name;
	int32_t number;
} EnumValue;

struct Enum {
	Enum *next_all;
	Message *parent;
	Pos pos;
	const char *name;
	char *full_name;
	EnumValue *values, **values_tail;
	size_t n_values;
	int allow_alias;
	Range *reserved_ranges, **ranges_tail;
	Name *reserved_names, **names_tail;
	ProtobufCEnumDescriptor *desc;
};

/* ------------------------------------------------------------------ */
/* symbols */

typedef struct {
	const char *name;
	Message *msg;
	Enum *en;
	int ns;			/* a prefix of a name: a package or an enclosing message */
	int val;		/* an enum value */
} Sym;

typedef struct {
	Sym *slots;
	size_t cap, n;
} SymTable;

/* ------------------------------------------------------------------ */
/* the parser */

typedef struct {
	Arena *arena;
	ProtobufCRegistry *registry;
	jmp_buf jb;
	const char *in;
	size_t len, at, line, col;

	Tok la[3];
	size_t n_la;

	int syntax;			/* 2 or 3 */
	const char *package;		/* "" if none */
	int have_package;
	Message *messages, **messages_tail;	/* all, in order of declaration */
	Enum *enums, **enums_tail;
	size_t n_messages, n_enums;
	SymTable syms;

	const ProtobufCFeatures *feats[16];
	size_t n_feats;
	int built, adopted;

	/* the error */
	ErrorCode code;
	Pos epos;
	char emsg[256];
} Parser;

static void
fail(Parser *P, ErrorCode code, Pos pos, const char *fmt, ...)
{
	va_list ap;

	P->code = code;
	P->epos = pos;
	va_start(ap, fmt);
	vsnprintf(P->emsg, sizeof P->emsg, fmt, ap);
	va_end(ap);
	longjmp(P->jb, 1);
}

static void *
pnew(Parser *P, size_t n)
{
	void *p = arena_alloc(P->arena, n);

	if (p == NULL) {
		Pos pos = { P->at, P->line, P->col };

		fail(P, PROTOBUF_C_REGISTRY_ERROR_NOMEM, pos, "out of memory");
	}
	return p;
}

static char *
pstrndup(Parser *P, const char *s, size_t n)
{
	char *p = pnew(P, n + 1);

	memcpy(p, s, n);
	return p;
}

static char *
pstrdup(Parser *P, const char *s)
{
	return pstrndup(P, s, strlen(s));
}

static char *
pjoin(Parser *P, const char *a, const char *b)
{
	size_t la = strlen(a), lb = strlen(b);
	char *p;

	if (la == 0)
		return pstrndup(P, b, lb);
	p = pnew(P, la + 1 + lb + 1);
	memcpy(p, a, la);
	p[la] = '.';
	memcpy(p + la + 1, b, lb);
	return p;
}

/* ------------------------------------------------------------------ */
/* the lexer */

static int
cur(const Parser *P)
{
	return P->at < P->len ? (unsigned char) P->in[P->at] : -1;
}

static int
at(const Parser *P, size_t k)
{
	return P->at + k < P->len ? (unsigned char) P->in[P->at + k] : -1;
}

static void
step(Parser *P)
{
	if (P->at >= P->len)
		return;
	if (P->in[P->at] == '\n') {
		P->line++;
		P->col = 1;
	} else {
		P->col++;
	}
	P->at++;
}

static Pos
here(const Parser *P)
{
	Pos p = { P->at, P->line, P->col };

	return p;
}

static int
is_alpha(int c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static int
is_digit(int c)
{
	return c >= '0' && c <= '9';
}

static int
hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static void
skip_space(Parser *P)
{
	for (;;) {
		int c = cur(P);

		if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
		    c == '\v') {
			step(P);
		} else if (c == '/' && at(P, 1) == '/') {
			while (cur(P) != -1 && cur(P) != '\n')
				step(P);
		} else if (c == '/' && at(P, 1) == '*') {
			Pos start = here(P);

			step(P);
			step(P);
			while (!(cur(P) == '*' && at(P, 1) == '/')) {
				if (cur(P) == -1)
					fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, start,
					     "unterminated comment");
				step(P);
			}
			step(P);
			step(P);
		} else {
			return;
		}
	}
}

static size_t
put_utf8(char *out, uint32_t cp)
{
	if (cp < 0x80) {
		out[0] = (char) cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (char) (0xC0 | (cp >> 6));
		out[1] = (char) (0x80 | (cp & 63));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = (char) (0xE0 | (cp >> 12));
		out[1] = (char) (0x80 | ((cp >> 6) & 63));
		out[2] = (char) (0x80 | (cp & 63));
		return 3;
	}
	out[0] = (char) (0xF0 | (cp >> 18));
	out[1] = (char) (0x80 | ((cp >> 12) & 63));
	out[2] = (char) (0x80 | ((cp >> 6) & 63));
	out[3] = (char) (0x80 | (cp & 63));
	return 4;
}

/* At the opening quote. The decoded text is never longer than the source. */
static void
lex_string(Parser *P, Tok *t)
{
	int quote = cur(P);
	char *out;
	size_t n = 0, raw = 0;

	/* the source of the string bounds its decoded length: find its end */
	while (P->at + 1 + raw < P->len && P->in[P->at + 1 + raw] != quote &&
	       P->in[P->at + 1 + raw] != '\n')
		raw += P->in[P->at + 1 + raw] == '\\' ? 2 : 1;
	out = pnew(P, raw + 2);
	step(P);
	for (;;) {
		int c = cur(P);
		Pos epos = here(P);

		if (c == -1 || c == '\n')
			fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t->pos,
			     "unterminated string");
		step(P);
		if (c == quote)
			break;
		if (c != '\\') {
			out[n++] = (char) c;
			continue;
		}
		c = cur(P);
		step(P);
		switch (c) {
		case 'a': out[n++] = '\a'; break;
		case 'b': out[n++] = '\b'; break;
		case 'f': out[n++] = '\f'; break;
		case 'n': out[n++] = '\n'; break;
		case 'r': out[n++] = '\r'; break;
		case 't': out[n++] = '\t'; break;
		case 'v': out[n++] = '\v'; break;
		case '\\': case '\'': case '"': case '?': out[n++] = (char) c; break;
		case 'x': case 'X': {
			int v = 0, k;

			if (hexval(cur(P)) < 0)
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, epos,
				     "\\x needs hexadecimal digits");
			for (k = 0; k < 2 && hexval(cur(P)) >= 0; k++) {
				v = v * 16 + hexval(cur(P));
				step(P);
			}
			out[n++] = (char) v;
			break;
		}
		case 'u': case 'U': {
			int digits = c == 'u' ? 4 : 8, k;
			uint32_t cp = 0;

			for (k = 0; k < digits; k++) {
				if (hexval(cur(P)) < 0)
					fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, epos,
					     "bad unicode escape");
				cp = cp * 16 + (uint32_t) hexval(cur(P));
				step(P);
			}
			if (cp > 0x10FFFF || (cp >= 0xD800 && cp < 0xE000))
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, epos,
				     "bad unicode escape");
			n += put_utf8(out + n, cp);
			break;
		}
		default:
			if (c >= '0' && c <= '7') {
				int v = c - '0', k;

				for (k = 0; k < 2 && cur(P) >= '0' && cur(P) <= '7'; k++) {
					v = v * 8 + (cur(P) - '0');
					step(P);
				}
				out[n++] = (char) v;
			} else {
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, epos,
				     "bad escape in string");
			}
		}
	}
	out[n] = '\0';
	t->kind = T_STRING;
	t->sval = out;
	t->slen = n;
}

static double
text_to_double(const char *t, size_t n)
{
	char buf[128], *tmp = buf, *end;
	const char *point = localeconv()->decimal_point;
	size_t i;
	double d;

	if (n >= sizeof buf)
		return INFINITY;
	for (i = 0; i < n; i++)
		tmp[i] = (t[i] == '.' && point[0] != '\0') ? point[0] : t[i];
	tmp[n] = '\0';
	d = strtod(tmp, &end);
	return d;
}

static void
lex_number(Parser *P, Tok *t)
{
	size_t start = P->at;
	int is_float = 0;

	if (cur(P) == '0' && (at(P, 1) == 'x' || at(P, 1) == 'X')) {
		uint64_t v = 0;

		step(P);
		step(P);
		if (hexval(cur(P)) < 0)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t->pos,
			     "bad hexadecimal number");
		while (hexval(cur(P)) >= 0) {
			if (v > (UINT64_MAX >> 4))
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t->pos,
				     "number too large");
			v = v * 16 + (uint64_t) hexval(cur(P));
			step(P);
		}
		t->kind = T_INT;
		t->ival = v;
	} else {
		while (is_digit(cur(P)))
			step(P);
		if (cur(P) == '.') {
			is_float = 1;
			step(P);
			while (is_digit(cur(P)))
				step(P);
		}
		if (cur(P) == 'e' || cur(P) == 'E') {
			int k = 1;

			if (at(P, k) == '+' || at(P, k) == '-')
				k++;
			if (is_digit(at(P, k))) {
				is_float = 1;
				while (k-- > 0)
					step(P);
				while (is_digit(cur(P)))
					step(P);
			}
		}
		if (is_float) {
			t->kind = T_FLOAT;
			t->fval = text_to_double(P->in + start, P->at - start);
			if (cur(P) == 'f' || cur(P) == 'F')
				step(P);
		} else {
			uint64_t v = 0;
			size_t i = start;
			int octal = P->in[start] == '0' && P->at - start > 1;

			for (; i < P->at; i++) {
				unsigned d = (unsigned) (P->in[i] - '0');

				if (octal && d > 7)
					fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t->pos,
					     "bad octal number");
				if (v > (UINT64_MAX - d) / (octal ? 8 : 10))
					fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t->pos,
					     "number too large");
				v = v * (octal ? 8 : 10) + d;
			}
			t->kind = T_INT;
			t->ival = v;
		}
	}
	if (is_alpha(cur(P)) || is_digit(cur(P)))
		fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, here(P),
		     "a number is followed by letters");
}

static void
lex(Parser *P, Tok *t)
{
	int c;

	memset(t, 0, sizeof *t);
	skip_space(P);
	t->pos = here(P);
	c = cur(P);
	t->text = P->in + P->at;
	if (c == -1) {
		t->kind = T_EOF;
		return;
	}
	if (is_alpha(c)) {
		while (is_alpha(cur(P)) || is_digit(cur(P)))
			step(P);
		t->kind = T_IDENT;
	} else if (is_digit(c) || (c == '.' && is_digit(at(P, 1)))) {
		lex_number(P, t);
	} else if (c == '"' || c == '\'') {
		lex_string(P, t);
	} else if (c < 0x20 || c >= 0x7f || strchr("{}[]()<>=;,.:-+/*", c) == NULL) {
		fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t->pos,
		     "unexpected character 0x%02x", (unsigned) c);
	} else {
		step(P);
		t->kind = T_SYM;
		t->sym = (char) c;
	}
	t->len = (size_t) (P->in + P->at - t->text);
}

/* The next token without consuming it; `k` is 0, 1 or 2. */
static Tok *
peek(Parser *P, size_t k)
{
	while (P->n_la <= k) {
		lex(P, &P->la[P->n_la]);
		P->n_la++;
	}
	return &P->la[k];
}

static Tok
advance(Parser *P)
{
	Tok t = *peek(P, 0);

	memmove(&P->la[0], &P->la[1], (P->n_la - 1) * sizeof P->la[0]);
	P->n_la--;
	return t;
}

static int
is_kw(const Tok *t, const char *kw)
{
	return t->kind == T_IDENT && t->len == strlen(kw) && memcmp(t->text, kw, t->len) == 0;
}

static int
is_sym(const Tok *t, char c)
{
	return t->kind == T_SYM && t->sym == c;
}

static const char *
describe(const Tok *t, char *buf, size_t n)
{
	if (t->kind == T_EOF)
		return "the end of the text";
	if (t->kind == T_STRING)
		return "a string";
	snprintf(buf, n, "\"%.*s\"", (int) (t->len > 30 ? 30 : t->len), t->text);
	return buf;
}

static void
syntax_error(Parser *P, const Tok *t, const char *expected)
{
	char buf[48];

	fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t->pos, "expected %s, found %s",
	     expected, describe(t, buf, sizeof buf));
}

static Tok
expect_sym(Parser *P, char c)
{
	Tok *t = peek(P, 0);
	char what[8];

	if (!is_sym(t, c)) {
		snprintf(what, sizeof what, "\"%c\"", c);
		syntax_error(P, t, what);
	}
	return advance(P);
}

static int
accept_sym(Parser *P, char c)
{
	if (is_sym(peek(P, 0), c)) {
		advance(P);
		return 1;
	}
	return 0;
}

static Tok
expect_ident(Parser *P, const char *what)
{
	Tok *t = peek(P, 0);

	if (t->kind != T_IDENT)
		syntax_error(P, t, what);
	return advance(P);
}

static void
expect_kw(Parser *P, const char *kw)
{
	Tok *t = peek(P, 0);

	if (!is_kw(t, kw))
		syntax_error(P, t, kw);
	advance(P);
}

static char *
ident_text(Parser *P, const Tok *t)
{
	return pstrndup(P, t->text, t->len);
}

/* ------------------------------------------------------------------ */
/* the parser: constants and options */

static const struct {
	const char *name;
	ProtobufCType type;
} scalar_types[] = {
	{ "double", PROTOBUF_C_TYPE_DOUBLE }, { "float", PROTOBUF_C_TYPE_FLOAT },
	{ "int32", PROTOBUF_C_TYPE_INT32 }, { "int64", PROTOBUF_C_TYPE_INT64 },
	{ "uint32", PROTOBUF_C_TYPE_UINT32 }, { "uint64", PROTOBUF_C_TYPE_UINT64 },
	{ "sint32", PROTOBUF_C_TYPE_SINT32 }, { "sint64", PROTOBUF_C_TYPE_SINT64 },
	{ "fixed32", PROTOBUF_C_TYPE_FIXED32 }, { "fixed64", PROTOBUF_C_TYPE_FIXED64 },
	{ "sfixed32", PROTOBUF_C_TYPE_SFIXED32 }, { "sfixed64", PROTOBUF_C_TYPE_SFIXED64 },
	{ "bool", PROTOBUF_C_TYPE_BOOL }, { "string", PROTOBUF_C_TYPE_STRING },
	{ "bytes", PROTOBUF_C_TYPE_BYTES }
};

static int
scalar_type_of(const Tok *t, ProtobufCType *out)
{
	size_t i;

	if (t->kind != T_IDENT)
		return 0;
	for (i = 0; i < sizeof scalar_types / sizeof scalar_types[0]; i++)
		if (is_kw(t, scalar_types[i].name)) {
			*out = scalar_types[i].type;
			return 1;
		}
	return 0;
}

/* Skip tokens up to and including the '}' that closes the '{' just consumed. */
static void
skip_braces(Parser *P)
{
	int depth = 1;

	while (depth > 0) {
		Tok t = advance(P);

		if (t.kind == T_EOF)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t.pos, "unterminated \"{\"");
		if (is_sym(&t, '{'))
			depth++;
		else if (is_sym(&t, '}'))
			depth--;
	}
}

/* A constant, as in `x = <constant>` of an option or a default. */
static void
parse_const(Parser *P, Const *c)
{
	Tok t = advance(P);
	int neg = 0;

	memset(c, 0, sizeof *c);
	c->pos = t.pos;
	if (is_sym(&t, '-') || is_sym(&t, '+')) {
		neg = t.sym == '-';
		t = advance(P);
		if (t.kind != T_INT && t.kind != T_FLOAT &&
		    !(t.kind == T_IDENT && (is_kw(&t, "inf") || is_kw(&t, "nan"))))
			syntax_error(P, &t, "a number");
	}
	c->neg = neg;
	switch (t.kind) {
	case T_INT:
		c->kind = C_INT;
		c->ival = t.ival;
		break;
	case T_FLOAT:
		c->kind = C_FLOAT;
		c->fval = t.fval;
		break;
	case T_IDENT:
		c->kind = C_IDENT;
		c->sval = ident_text(P, &t);
		c->slen = t.len;
		break;
	case T_STRING: {
		/* adjacent strings are one */
		char *s = t.sval;
		size_t n = t.slen;

		while (peek(P, 0)->kind == T_STRING) {
			Tok u = advance(P);
			char *ns = pnew(P, n + u.slen + 1);

			memcpy(ns, s, n);
			memcpy(ns + n, u.sval, u.slen);
			s = ns;
			n += u.slen;
		}
		c->kind = C_STRING;
		c->sval = s;
		c->slen = n;
		break;
	}
	case T_SYM:
		if (t.sym == '{') {
			skip_braces(P);
			c->kind = C_AGGREGATE;
			break;
		}
		/* fall through */
	default:
		syntax_error(P, &t, "a value");
	}
}

/* An option name: `foo`, `(foo.bar).baz`. Returns the text of a plain one
 * and "" for others (extension options), which no one looks at. */
static const char *
parse_option_name(Parser *P)
{
	Tok t = peek(P, 0)[0];
	const char *plain = "";

	if (is_sym(&t, '(')) {
		advance(P);
		accept_sym(P, '.');
		expect_ident(P, "an option name");
		while (accept_sym(P, '.'))
			expect_ident(P, "an option name");
		expect_sym(P, ')');
	} else {
		Tok id = expect_ident(P, "an option name");

		plain = ident_text(P, &id);
	}
	while (is_sym(peek(P, 0), '.')) {
		advance(P);
		if (is_sym(peek(P, 0), '('))
			advance(P), expect_ident(P, "an option name"),
			expect_sym(P, ')');
		else
			expect_ident(P, "an option name");
		plain = "";
	}
	return plain;
}

static int
const_bool(Parser *P, const Const *c, const char *what)
{
	if (c->kind == C_IDENT && strcmp(c->sval, "true") == 0)
		return 1;
	if (c->kind == C_IDENT && strcmp(c->sval, "false") == 0)
		return 0;
	fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos, "%s must be true or false", what);
	return 0;
}

/* `option name = value;` of any level: syntax checked, nothing kept except
 * what `name_out` (if not NULL) says. */
static void
parse_option_statement(Parser *P, const char **name_out, Const *value_out)
{
	Const c;
	const char *name;

	expect_kw(P, "option");
	name = parse_option_name(P);
	expect_sym(P, '=');
	parse_const(P, &c);
	expect_sym(P, ';');
	if (name_out != NULL)
		*name_out = name;
	if (value_out != NULL)
		*value_out = c;
}

/* `[ name = value, ... ]` of a field. */
static void
parse_field_options(Parser *P, Field *f)
{
	expect_sym(P, '[');
	do {
		Const c;
		const char *name = parse_option_name(P);

		expect_sym(P, '=');
		parse_const(P, &c);
		if (strcmp(name, "default") == 0) {
			f->has_default = 1;
			f->def = c;
		} else if (strcmp(name, "packed") == 0) {
			f->packed_set = 1;
			f->packed = const_bool(P, &c, "packed");
		} else if (strcmp(name, "deprecated") == 0) {
			f->deprecated = const_bool(P, &c, "deprecated");
		} else if (strcmp(name, "json_name") == 0) {
			if (c.kind != C_STRING)
				fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c.pos,
				     "json_name must be a string");
			f->json_name = c.sval;
		}
	} while (accept_sym(P, ','));
	expect_sym(P, ']');
}

/* ------------------------------------------------------------------ */
/* the parser: declarations */

static char *
camel(Parser *P, const char *name)
{
	char *out = pnew(P, strlen(name) + 1);
	size_t n = 0;
	int up = 1;

	for (; *name != '\0'; name++) {
		if (*name == '_') {
			up = 1;
		} else if (up) {
			out[n++] = (*name >= 'a' && *name <= 'z') ? (char) (*name - 'a' + 'A') : *name;
			up = 0;
		} else {
			out[n++] = *name;
		}
	}
	out[n] = '\0';
	return out;
}

static Message *
new_message(Parser *P, Message *parent, const char *name, Pos pos)
{
	Message *m = pnew(P, sizeof *m);

	m->parent = parent;
	m->name = name;
	m->pos = pos;
	m->fields_tail = &m->fields;
	m->oneofs_tail = &m->oneofs;
	m->ranges_tail = &m->reserved_ranges;
	m->names_tail = &m->reserved_names;
	*P->messages_tail = m;
	P->messages_tail = &m->next_all;
	P->n_messages++;
	return m;
}

static void
add_field(Message *m, Field *f)
{
	f->owner = m;
	*m->fields_tail = f;
	m->fields_tail = &f->next;
	m->n_fields++;
}

/* A type name: `.a.b.C`, `a.b.C`, `C`. */
static char *
parse_type_name(Parser *P)
{
	char buf[512];
	size_t n = 0;
	Tok t;

	if (is_sym(peek(P, 0), '.'))
		buf[n++] = (char) advance(P).sym;
	for (;;) {
		t = expect_ident(P, "a type name");
		if (n + t.len + 2 >= sizeof buf)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t.pos, "name too long");
		memcpy(buf + n, t.text, t.len);
		n += t.len;
		if (!is_sym(peek(P, 0), '.'))
			break;
		advance(P);
		buf[n++] = '.';
	}
	return pstrndup(P, buf, n);
}

static uint32_t
parse_field_number(Parser *P, Pos *pos)
{
	Tok t = advance(P);

	if (t.kind != T_INT)
		syntax_error(P, &t, "a field number");
	*pos = t.pos;
	if (t.ival == 0 || t.ival > MAX_FIELD_NUMBER ||
	    (t.ival >= 19000 && t.ival <= 19999))
		fail(P, PROTOBUF_C_REGISTRY_ERROR_FIELD_NUMBER, t.pos,
		     "field number %llu is not valid", (unsigned long long) t.ival);
	return (uint32_t) t.ival;
}

static Label
default_label(const Parser *P, Oneof *oneof)
{
	/* what protoc-gen-c makes of a field without a label: proto3 fields have
	 * no presence of their own (also in a oneof), proto2 oneof members are
	 * optional */
	(void) oneof;
	return P->syntax == 3 ? L_IMPLICIT : L_OPTIONAL;
}

static void parse_map_field(Parser *P, Message *m, Label label_unused);

/* `[label] type name = N [options];` inside a message or a oneof. */
static void
parse_field(Parser *P, Message *m, Oneof *oneof)
{
	Field *f = pnew(P, sizeof *f);
	Tok t = *peek(P, 0);
	int has_label = 0;
	Tok name;

	if (is_kw(&t, "optional") || is_kw(&t, "required") || is_kw(&t, "repeated")) {
		if (oneof != NULL)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t.pos,
			     "fields in a oneof have no label");
		advance(P);
		has_label = 1;
		if (is_kw(&t, "required")) {
			if (P->syntax == 3)
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, t.pos,
				     "required is not allowed in proto3");
			f->label = L_REQUIRED;
		} else if (is_kw(&t, "repeated")) {
			f->label = L_REPEATED;
		} else {
			f->label = L_OPTIONAL;
		}
	} else if (oneof != NULL) {
		f->label = default_label(P, oneof);
	} else if (P->syntax == 2 && !(is_kw(&t, "map") && is_sym(peek(P, 1), '<'))) {
		syntax_error(P, &t, "\"optional\", \"required\" or \"repeated\"");
	} else {
		f->label = L_IMPLICIT;
	}
	t = *peek(P, 0);
	if (is_kw(&t, "group"))
		fail(P, PROTOBUF_C_REGISTRY_ERROR_UNSUPPORTED, t.pos,
		     "groups are not supported");
	if (is_kw(&t, "map") && is_sym(peek(P, 1), '<')) {
		if (has_label || oneof != NULL)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, t.pos,
			     "a map field cannot have a label or be in a oneof");
		parse_map_field(P, m, 0);
		return;
	}
	f->pos_type = t.pos;
	if (scalar_type_of(&t, &f->ptype) && !is_sym(peek(P, 1), '.')) {
		advance(P);
		f->is_scalar = 1;
	} else {
		f->type_name = parse_type_name(P);
	}
	name = expect_ident(P, "a field name");
	f->pos_name = name.pos;
	f->name = ident_text(P, &name);
	expect_sym(P, '=');
	f->number = parse_field_number(P, &f->pos_number);
	if (is_sym(peek(P, 0), '['))
		parse_field_options(P, f);
	expect_sym(P, ';');
	f->oneof = oneof;
	if (oneof != NULL)
		oneof->n_fields++;
	add_field(m, f);
}

/* `map<K, V> name = N [options];` The entry message is made here. */
static void
parse_map_field(Parser *P, Message *m, Label label_unused)
{
	Field *f = pnew(P, sizeof *f), *key, *value;
	Tok t, name;
	Message *entry;
	char *entry_name;
	size_t en;

	(void) label_unused;
	advance(P);			/* map */
	expect_sym(P, '<');
	key = pnew(P, sizeof *key);
	value = pnew(P, sizeof *value);
	t = *peek(P, 0);
	key->pos_type = t.pos;
	if (!scalar_type_of(&t, &key->ptype) || key->ptype == PROTOBUF_C_TYPE_FLOAT ||
	    key->ptype == PROTOBUF_C_TYPE_DOUBLE || key->ptype == PROTOBUF_C_TYPE_BYTES)
		fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, t.pos,
		     "the key of a map must be an integer type, bool or string");
	advance(P);
	key->is_scalar = 1;
	expect_sym(P, ',');
	t = *peek(P, 0);
	value->pos_type = t.pos;
	if (is_kw(&t, "map") && is_sym(peek(P, 1), '<'))
		fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, t.pos,
		     "the value of a map cannot be a map");
	if (scalar_type_of(&t, &value->ptype) && !is_sym(peek(P, 1), '.')) {
		advance(P);
		value->is_scalar = 1;
	} else {
		value->type_name = parse_type_name(P);
	}
	expect_sym(P, '>');
	name = expect_ident(P, "a field name");
	f->pos_type = key->pos_type;
	f->pos_name = name.pos;
	f->name = ident_text(P, &name);
	expect_sym(P, '=');
	f->number = parse_field_number(P, &f->pos_number);
	if (is_sym(peek(P, 0), '['))
		parse_field_options(P, f);
	expect_sym(P, ';');

	/* the entry message: nested in m, with the key and the value as 1 and 2 */
	{
		char *c = camel(P, f->name);

		en = strlen(c);
		entry_name = pnew(P, en + 6);
		memcpy(entry_name, c, en);
		memcpy(entry_name + en, "Entry", 6);
	}
	entry = new_message(P, m, entry_name, name.pos);
	entry->is_map_entry = 1;
	key->name = "key";
	key->number = 1;
	key->label = default_label(P, NULL);
	key->pos_name = key->pos_number = name.pos;
	value->name = "value";
	value->number = 2;
	value->label = default_label(P, NULL);
	value->pos_name = value->pos_number = name.pos;
	add_field(entry, key);
	add_field(entry, value);
	f->label = L_REPEATED;
	f->is_map = 1;
	f->map_entry = entry;
	f->type_name = NULL;
	add_field(m, f);
}

static void
parse_oneof(Parser *P, Message *m)
{
	Oneof *o = pnew(P, sizeof *o);
	Tok name;

	advance(P);			/* oneof */
	name = expect_ident(P, "a oneof name");
	o->name = ident_text(P, &name);
	o->pos = name.pos;
	*m->oneofs_tail = o;
	m->oneofs_tail = &o->next;
	expect_sym(P, '{');
	while (!is_sym(peek(P, 0), '}')) {
		Tok *t = peek(P, 0);

		if (t->kind == T_EOF)
			syntax_error(P, t, "\"}\"");
		if (is_sym(t, ';'))
			advance(P);
		else if (is_kw(t, "option"))
			parse_option_statement(P, NULL, NULL);
		else
			parse_field(P, m, o);
	}
	advance(P);
	if (o->n_fields == 0)
		fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, o->pos,
		     "the oneof \"%s\" has no fields", o->name);
}

static int64_t
parse_reserved_number(Parser *P, int allow_negative, int64_t max)
{
	Tok t = advance(P);
	int neg = 0;

	if (is_sym(&t, '-') && allow_negative) {
		neg = 1;
		t = advance(P);
	}
	if (is_kw(&t, "max"))
		return max;
	if (t.kind != T_INT)
		syntax_error(P, &t, "a number");
	if (t.ival > (uint64_t) INT64_MAX / 2)
		fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t.pos, "number too large");
	return neg ? -(int64_t) t.ival : (int64_t) t.ival;
}

/* `reserved 2, 15, 9 to 11, 40 to max;` or `reserved "foo", "bar";` */
static void
parse_reserved(Parser *P, Range ***ranges_tail, Name ***names_tail, int is_enum)
{
	Tok t;

	advance(P);			/* reserved */
	t = *peek(P, 0);
	if (t.kind == T_STRING) {
		do {
			Name *n = pnew(P, sizeof *n);
			Tok s = advance(P);

			if (s.kind != T_STRING)
				syntax_error(P, &s, "a name in quotes");
			n->pos = s.pos;
			n->name = s.sval;
			**names_tail = n;
			*names_tail = &n->next;
		} while (accept_sym(P, ','));
	} else {
		do {
			Range *r = pnew(P, sizeof *r);
			int64_t max = is_enum ? INT32_MAX : MAX_FIELD_NUMBER;

			r->pos = peek(P, 0)->pos;
			r->lo = parse_reserved_number(P, is_enum, max);
			r->hi = r->lo;
			if (is_kw(peek(P, 0), "to")) {
				advance(P);
				r->hi = parse_reserved_number(P, is_enum, max);
			}
			if (r->hi < r->lo)
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, r->pos,
				     "the end of a reserved range is before its start");
			**ranges_tail = r;
			*ranges_tail = &r->next;
		} while (accept_sym(P, ','));
	}
	expect_sym(P, ';');
}

static void
parse_enum(Parser *P, Message *parent)
{
	Enum *e = pnew(P, sizeof *e);
	Tok name;

	advance(P);			/* enum */
	name = expect_ident(P, "an enum name");
	e->name = ident_text(P, &name);
	e->pos = name.pos;
	e->parent = parent;
	e->values_tail = &e->values;
	e->ranges_tail = &e->reserved_ranges;
	e->names_tail = &e->reserved_names;
	*P->enums_tail = e;
	P->enums_tail = &e->next_all;
	P->n_enums++;
	expect_sym(P, '{');
	while (!is_sym(peek(P, 0), '}')) {
		Tok *t = peek(P, 0);

		if (t->kind == T_EOF)
			syntax_error(P, t, "\"}\"");
		if (is_sym(t, ';')) {
			advance(P);
		} else if (is_kw(t, "option")) {
			const char *oname = "";
			Const c;

			parse_option_statement(P, &oname, &c);
			if (strcmp(oname, "allow_alias") == 0)
				e->allow_alias = const_bool(P, &c, "allow_alias");
		} else if (is_kw(t, "reserved")) {
			parse_reserved(P, &e->ranges_tail, &e->names_tail, 1);
		} else {
			EnumValue *v = pnew(P, sizeof *v);
			Tok vn = expect_ident(P, "an enum value name"), num;
			int neg = 0;

			v->name = ident_text(P, &vn);
			v->pos = vn.pos;
			expect_sym(P, '=');
			if (accept_sym(P, '-'))
				neg = 1;
			num = advance(P);
			if (num.kind != T_INT)
				syntax_error(P, &num, "a number");
			if (num.ival > (neg ? 2147483648ull : 2147483647ull))
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, num.pos,
				     "enum value out of range");
			v->number = neg ? (int32_t) -(int64_t) num.ival : (int32_t) num.ival;
			if (is_sym(peek(P, 0), '[')) {	/* options: none are used */
				advance(P);
				do {
					Const c;

					parse_option_name(P);
					expect_sym(P, '=');
					parse_const(P, &c);
				} while (accept_sym(P, ','));
				expect_sym(P, ']');
			}
			expect_sym(P, ';');
			*e->values_tail = v;
			e->values_tail = &v->next;
			e->n_values++;
		}
	}
	advance(P);
	if (e->n_values == 0)
		fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, e->pos,
		     "the enum \"%s\" has no values", e->name);
}

static void
parse_message(Parser *P, Message *parent, int depth)
{
	Message *m;
	Tok name;

	if (depth > MAX_NESTING)
		fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, peek(P, 0)->pos,
		     "messages nested too deeply");
	advance(P);			/* message */
	name = expect_ident(P, "a message name");
	m = new_message(P, parent, ident_text(P, &name), name.pos);
	expect_sym(P, '{');
	for (;;) {
		Tok *t = peek(P, 0);

		if (is_sym(t, '}'))
			break;
		if (t->kind == T_EOF)
			syntax_error(P, t, "\"}\"");
		if (is_sym(t, ';')) {
			advance(P);
		} else if (is_kw(t, "message") && peek(P, 1)->kind == T_IDENT) {
			parse_message(P, m, depth + 1);
		} else if (is_kw(t, "enum") && peek(P, 1)->kind == T_IDENT) {
			parse_enum(P, m);
		} else if (is_kw(t, "oneof") && peek(P, 1)->kind == T_IDENT) {
			parse_oneof(P, m);
		} else if (is_kw(t, "option")) {
			parse_option_statement(P, NULL, NULL);
		} else if (is_kw(t, "reserved")) {
			parse_reserved(P, &m->ranges_tail, &m->names_tail, 0);
		} else if (is_kw(t, "extensions")) {
			/* ranges of extension numbers: ignored */
			while (!is_sym(peek(P, 0), ';')) {
				if (peek(P, 0)->kind == T_EOF)
					syntax_error(P, peek(P, 0), "\";\"");
				advance(P);
			}
			advance(P);
		} else if (is_kw(t, "extend")) {
			advance(P);
			parse_type_name(P);
			expect_sym(P, '{');
			skip_braces(P);
		} else {
			parse_field(P, m, NULL);
		}
	}
	advance(P);
}

static void
parse_file(Parser *P)
{
	Tok *t = peek(P, 0);

	if (is_kw(t, "edition") && is_sym(peek(P, 1), '='))
		fail(P, PROTOBUF_C_REGISTRY_ERROR_UNSUPPORTED, t->pos,
		     "editions are not supported");
	if (is_kw(t, "syntax") && is_sym(peek(P, 1), '=')) {
		Tok s;

		advance(P);
		advance(P);
		s = advance(P);
		if (s.kind != T_STRING)
			syntax_error(P, &s, "a string");
		if (strcmp(s.sval, "proto2") == 0)
			P->syntax = 2;
		else if (strcmp(s.sval, "proto3") == 0)
			P->syntax = 3;
		else
			fail(P, PROTOBUF_C_REGISTRY_ERROR_UNSUPPORTED, s.pos,
			     "unknown syntax \"%.20s\"", s.sval);
		expect_sym(P, ';');
	}
	for (;;) {
		t = peek(P, 0);
		if (t->kind == T_EOF)
			return;
		if (is_sym(t, ';')) {
			advance(P);
		} else if (is_kw(t, "package")) {
			char *name;

			advance(P);
			if (P->have_package)
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, t->pos,
				     "the package is declared twice");
			name = parse_type_name(P);
			if (name[0] == '.')
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SYNTAX, t->pos,
				     "a package name does not start with a dot");
			expect_sym(P, ';');
			P->package = name;
			P->have_package = 1;
		} else if (is_kw(t, "import")) {
			advance(P);
			if (is_kw(peek(P, 0), "public") || is_kw(peek(P, 0), "weak"))
				advance(P);
			if (peek(P, 0)->kind != T_STRING)
				syntax_error(P, peek(P, 0), "a file name in quotes");
			advance(P);
			expect_sym(P, ';');
		} else if (is_kw(t, "option")) {
			parse_option_statement(P, NULL, NULL);
		} else if (is_kw(t, "message")) {
			parse_message(P, NULL, 0);
		} else if (is_kw(t, "enum")) {
			parse_enum(P, NULL);
		} else if (is_kw(t, "service")) {
			advance(P);
			expect_ident(P, "a service name");
			expect_sym(P, '{');
			skip_braces(P);
		} else if (is_kw(t, "extend")) {
			advance(P);
			parse_type_name(P);
			expect_sym(P, '{');
			skip_braces(P);
		} else {
			syntax_error(P, t, "a declaration (message, enum, ...)");
		}
	}
}

/* ------------------------------------------------------------------ */
/* symbols and names */

static uint32_t
hash_str(const char *s)
{
	uint32_t h = 2166136261u;

	for (; *s != '\0'; s++)
		h = (h ^ (unsigned char) *s) * 16777619u;
	return h;
}

static Sym *
sym_find(const SymTable *t, const char *name)
{
	size_t i;

	if (t->cap == 0)
		return NULL;
	for (i = hash_str(name) & (t->cap - 1); t->slots[i].name != NULL;
	     i = (i + 1) & (t->cap - 1))
		if (strcmp(t->slots[i].name, name) == 0)
			return &t->slots[i];
	return NULL;
}

/* The slot of `name`, made if need be. */
static Sym *
sym_slot(Parser *P, const char *name)
{
	SymTable *t = &P->syms;
	size_t i;
	Sym *s = sym_find(t, name);

	if (s != NULL)
		return s;
	if ((t->n + 1) * 2 > t->cap) {
		size_t ncap = t->cap ? t->cap * 2 : 64, k;
		Sym *ns = pnew(P, ncap * sizeof *ns);

		for (k = 0; k < t->cap; k++) {
			Sym *o = &t->slots[k];

			if (o->name == NULL)
				continue;
			for (i = hash_str(o->name) & (ncap - 1); ns[i].name != NULL;
			     i = (i + 1) & (ncap - 1))
				;
			ns[i] = *o;
		}
		t->slots = ns;
		t->cap = ncap;
	}
	for (i = hash_str(name) & (t->cap - 1); t->slots[i].name != NULL;
	     i = (i + 1) & (t->cap - 1))
		;
	t->slots[i].name = name;
	t->n++;
	return &t->slots[i];
}

/* Every dotted prefix of `full` is a namespace (a package or a message). */
static void
add_prefixes(Parser *P, const char *full)
{
	const char *dot;

	for (dot = strchr(full, '.'); dot != NULL; dot = strchr(dot + 1, '.'))
		sym_slot(P, pstrndup(P, full, (size_t) (dot - full)))->ns = 1;
}

static void
collect_symbols(Parser *P)
{
	Message *m;
	Enum *e;

	for (m = P->messages; m != NULL; m = m->next_all) {
		Sym *s;

		m->full_name = pjoin(P, m->parent != NULL ? m->parent->full_name : P->package,
				     m->name);
		s = sym_slot(P, m->full_name);
		if (s->msg != NULL || s->en != NULL || s->val)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_DUPLICATE, m->pos,
			     "\"%s\" is already defined", m->full_name);
		s->msg = m;
		add_prefixes(P, m->full_name);
	}
	for (e = P->enums; e != NULL; e = e->next_all) {
		Sym *s;
		const char *scope = e->parent != NULL ? e->parent->full_name : P->package;
		EnumValue *v;

		e->full_name = pjoin(P, scope, e->name);
		s = sym_slot(P, e->full_name);
		if (s->msg != NULL || s->en != NULL || s->val)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_DUPLICATE, e->pos,
			     "\"%s\" is already defined", e->full_name);
		s->en = e;
		add_prefixes(P, e->full_name);
		/* the values are in the scope of the enum, not in the enum */
		for (v = e->values; v != NULL; v = v->next) {
			char *vname = pjoin(P, scope, v->name);

			s = sym_slot(P, vname);
			if (s->msg != NULL || s->en != NULL || s->val)
				fail(P, PROTOBUF_C_REGISTRY_ERROR_DUPLICATE, v->pos,
				     "\"%s\" is already defined in this scope", v->name);
			s->val = 1;
		}
	}
}

static int
name_exists(Parser *P, const char *full)
{
	const Sym *s = sym_find(&P->syms, full);

	if (s != NULL && (s->msg != NULL || s->en != NULL || s->ns))
		return 1;
	if (P->registry != NULL)
		return protobuf_c_registry_find_message(P->registry, full) != NULL ||
		       protobuf_c_registry_find_enum(P->registry, full) != NULL ||
		       protobuf_c_registry_find_service(P->registry, full) != NULL ||
		       protobuf_c_registry_find_namespace(P->registry, full) != NULL;
	return 0;
}

/* A message or enum of that qualified name, from the text or the registry. */
static int
find_type(Parser *P, const char *full, Field *f)
{
	const Sym *s = sym_find(&P->syms, full);

	if (s != NULL && s->msg != NULL) {
		f->ptype = PROTOBUF_C_TYPE_MESSAGE;
		f->rmsg = s->msg;
		return 1;
	}
	if (s != NULL && s->en != NULL) {
		f->ptype = PROTOBUF_C_TYPE_ENUM;
		f->renum = s->en;
		return 1;
	}
	if (P->registry != NULL) {
		f->xmsg = protobuf_c_registry_find_message(P->registry, full);
		if (f->xmsg != NULL) {
			f->ptype = PROTOBUF_C_TYPE_MESSAGE;
			return 1;
		}
		f->xenum = protobuf_c_registry_find_enum(P->registry, full);
		if (f->xenum != NULL) {
			f->ptype = PROTOBUF_C_TYPE_ENUM;
			return 1;
		}
	}
	return 0;
}

/*
 * Resolve the type name of `f`, which is in the scope of message `scope`, as
 * protoc does: the first part of the name is looked for in the innermost scope
 * outwards, and the scope that has it is the one that must have the rest.
 */
static void
resolve_type(Parser *P, Field *f, const Message *scope_msg)
{
	const char *name = f->type_name;

	if (name[0] == '.') {
		if (!find_type(P, name + 1, f))
			fail(P, PROTOBUF_C_REGISTRY_ERROR_UNRESOLVED, f->pos_type,
			     "\"%s\" is not defined", name);
		return;
	} else {
		const char *dot = strchr(name, '.');
		char *first = pstrndup(P, name, dot != NULL ? (size_t) (dot - name)
							    : strlen(name));
		const char *scope = scope_msg != NULL ? scope_msg->full_name : P->package;

		for (;;) {
			if (name_exists(P, pjoin(P, scope, first))) {
				if (!find_type(P, pjoin(P, scope, name), f))
					fail(P, PROTOBUF_C_REGISTRY_ERROR_UNRESOLVED,
					     f->pos_type, "\"%s\" is not a type", name);
				return;
			}
			if (scope[0] == '\0')
				break;
			{
				const char *d = strrchr(scope, '.');

				scope = d != NULL ? pstrndup(P, scope, (size_t) (d - scope)) : "";
			}
		}
		fail(P, PROTOBUF_C_REGISTRY_ERROR_UNRESOLVED, f->pos_type,
		     "\"%s\" is not defined", name);
	}
}

static void
resolve_all(Parser *P)
{
	Message *m;

	for (m = P->messages; m != NULL; m = m->next_all) {
		Field *f;

		for (f = m->fields; f != NULL; f = f->next) {
			if (f->is_map) {
				f->ptype = PROTOBUF_C_TYPE_MESSAGE;
				f->rmsg = f->map_entry;
			} else if (!f->is_scalar) {
				/* the types of a map's entry are those of the message
				 * that declares the map */
				resolve_type(P, f, m->is_map_entry ? m->parent : m);
			}
		}
	}
}

/* ------------------------------------------------------------------ */
/* checks */

static int
cmp_number(const void *a, const void *b)
{
	const Field *x = *(Field *const *) a, *y = *(Field *const *) b;

	if (x->number != y->number)
		return x->number < y->number ? -1 : 1;
	return x->pos_name.off < y->pos_name.off ? -1 : x->pos_name.off > y->pos_name.off;
}

static int
cmp_name(const void *a, const void *b)
{
	const Field *x = *(Field *const *) a, *y = *(Field *const *) b;
	int c = strcmp(x->name, y->name);

	if (c != 0)
		return c;
	return x->pos_name.off < y->pos_name.off ? -1 : x->pos_name.off > y->pos_name.off;
}

static int
packable(ProtobufCType t)
{
	return t != PROTOBUF_C_TYPE_STRING && t != PROTOBUF_C_TYPE_BYTES &&
	       t != PROTOBUF_C_TYPE_MESSAGE;
}

/* The default of a field, converted to what the descriptor points to. */
static void
convert_default(Parser *P, Field *f)
{
	const Const *c = &f->def;
	const char *what = "the default";

	if (P->syntax == 3)
		fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
		     "proto3 fields cannot have a default");
	if (f->label == L_REPEATED || f->ptype == PROTOBUF_C_TYPE_MESSAGE)
		fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
		     "this field cannot have a default");
	switch (f->ptype) {
	case PROTOBUF_C_TYPE_INT32:
	case PROTOBUF_C_TYPE_SINT32:
	case PROTOBUF_C_TYPE_SFIXED32: {
		int32_t v;

		if (c->kind != C_INT || (c->neg ? c->ival > 2147483648ull : c->ival > 2147483647ull))
			fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
			     "%s is not an int32", what);
		v = c->neg ? (int32_t) -(int64_t) c->ival : (int32_t) c->ival;
		f->defptr = pnew(P, 4);
		memcpy(f->defptr, &v, 4);
		break;
	}
	case PROTOBUF_C_TYPE_INT64:
	case PROTOBUF_C_TYPE_SINT64:
	case PROTOBUF_C_TYPE_SFIXED64: {
		int64_t v;

		if (c->kind != C_INT ||
		    (c->neg ? c->ival > (uint64_t) INT64_MAX + 1 : c->ival > (uint64_t) INT64_MAX))
			fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
			     "%s is not an int64", what);
		v = c->neg ? (c->ival == (uint64_t) INT64_MAX + 1 ? INT64_MIN
								   : -(int64_t) c->ival)
			   : (int64_t) c->ival;
		f->defptr = pnew(P, 8);
		memcpy(f->defptr, &v, 8);
		break;
	}
	case PROTOBUF_C_TYPE_UINT32:
	case PROTOBUF_C_TYPE_FIXED32: {
		uint32_t v;

		if (c->kind != C_INT || (c->neg && c->ival != 0) || c->ival > UINT32_MAX)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
			     "%s is not a uint32", what);
		v = (uint32_t) c->ival;
		f->defptr = pnew(P, 4);
		memcpy(f->defptr, &v, 4);
		break;
	}
	case PROTOBUF_C_TYPE_UINT64:
	case PROTOBUF_C_TYPE_FIXED64:
		if (c->kind != C_INT || (c->neg && c->ival != 0))
			fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
			     "%s is not a uint64", what);
		f->defptr = pnew(P, 8);
		memcpy(f->defptr, &c->ival, 8);
		break;
	case PROTOBUF_C_TYPE_FLOAT:
	case PROTOBUF_C_TYPE_DOUBLE: {
		double d;

		if (c->kind == C_INT)
			d = (double) c->ival;
		else if (c->kind == C_FLOAT)
			d = c->fval;
		else if (c->kind == C_IDENT && strcmp(c->sval, "inf") == 0)
			d = INFINITY;
		else if (c->kind == C_IDENT && strcmp(c->sval, "nan") == 0)
			d = NAN;
		else
			fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
			     "%s is not a number", what);
		if (c->neg)
			d = -d;
		if (f->ptype == PROTOBUF_C_TYPE_FLOAT) {
			float fl;

			if (d > 3.4028234663852886e38 || d < -3.4028234663852886e38)
				fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
				     "%s is out of range for a float", what);
			fl = (float) d;
			f->defptr = pnew(P, sizeof fl);
			memcpy(f->defptr, &fl, sizeof fl);
		} else {
			f->defptr = pnew(P, sizeof d);
			memcpy(f->defptr, &d, sizeof d);
		}
		break;
	}
	case PROTOBUF_C_TYPE_BOOL: {
		protobuf_c_boolean b;

		if (c->kind == C_IDENT && strcmp(c->sval, "true") == 0)
			b = 1;
		else if (c->kind == C_IDENT && strcmp(c->sval, "false") == 0)
			b = 0;
		else
			fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
			     "%s of a bool is true or false", what);
		f->defptr = pnew(P, sizeof b);
		memcpy(f->defptr, &b, sizeof b);
		break;
	}
	case PROTOBUF_C_TYPE_STRING:
		if (c->kind != C_STRING)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
			     "%s of a string is a string", what);
		f->defptr = c->sval;	/* the member is this very pointer */
		break;
	case PROTOBUF_C_TYPE_BYTES: {
		ProtobufCBinaryData *bd;

		if (c->kind != C_STRING)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
			     "%s of bytes is a string", what);
		bd = pnew(P, sizeof *bd);
		bd->len = c->slen;
		bd->data = (uint8_t *) c->sval;
		f->defptr = bd;
		break;
	}
	case PROTOBUF_C_TYPE_ENUM: {
		int32_t v = 0;
		int found = 0;

		if (c->kind != C_IDENT || c->neg)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
			     "%s of an enum is the name of a value", what);
		if (f->renum != NULL) {
			EnumValue *ev;

			for (ev = f->renum->values; ev != NULL; ev = ev->next)
				if (strcmp(ev->name, c->sval) == 0) {
					v = ev->number;
					found = 1;
					break;
				}
		} else if (f->xenum != NULL) {
			const ProtobufCEnumValue *ev =
				protobuf_c_enum_descriptor_get_value_by_name(f->xenum, c->sval);

			if (ev != NULL) {
				v = ev->value;
				found = 1;
			}
		}
		if (!found)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, c->pos,
			     "\"%s\" is not a value of the enum", c->sval);
		f->defptr = pnew(P, 4);
		memcpy(f->defptr, &v, 4);
		break;
	}
	case PROTOBUF_C_TYPE_MESSAGE:
		break;
	}
}

static int
in_ranges(const Range *r, int64_t v)
{
	for (; r != NULL; r = r->next)
		if (v >= r->lo && v <= r->hi)
			return 1;
	return 0;
}

static void
check_message(Parser *P, Message *m)
{
	Field **sorted, *f;
	size_t i, n = m->n_fields;

	if (n == 0)
		return;
	sorted = pnew(P, n * sizeof *sorted);
	for (f = m->fields, i = 0; f != NULL; f = f->next)
		sorted[i++] = f;
	qsort(sorted, n, sizeof *sorted, cmp_number);
	for (i = 1; i < n; i++)
		if (sorted[i]->number == sorted[i - 1]->number)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_FIELD_NUMBER,
			     sorted[i]->pos_number,
			     "field number %u is used by \"%s\" and by \"%s\"",
			     (unsigned) sorted[i]->number, sorted[i - 1]->name,
			     sorted[i]->name);
	qsort(sorted, n, sizeof *sorted, cmp_name);
	for (i = 1; i < n; i++)
		if (strcmp(sorted[i]->name, sorted[i - 1]->name) == 0)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_DUPLICATE, sorted[i]->pos_name,
			     "the field name \"%s\" is used twice in \"%s\"",
			     sorted[i]->name, m->name);
	for (f = m->fields; f != NULL; f = f->next) {
		Name *rn;

		if (in_ranges(m->reserved_ranges, f->number))
			fail(P, PROTOBUF_C_REGISTRY_ERROR_FIELD_NUMBER, f->pos_number,
			     "field number %u is reserved", (unsigned) f->number);
		for (rn = m->reserved_names; rn != NULL; rn = rn->next)
			if (strcmp(rn->name, f->name) == 0)
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, f->pos_name,
				     "the field name \"%s\" is reserved", f->name);
		if (f->packed_set) {
			if (f->label != L_REPEATED || !packable(f->ptype))
				fail(P, PROTOBUF_C_REGISTRY_ERROR_OPTION, f->pos_name,
				     "only repeated fields of numbers, bools and enums can be packed");
		}
		if (f->has_default)
			convert_default(P, f);
	}
}

static void
check_enum(Parser *P, Enum *e)
{
	EnumValue *v, *w;

	if (P->syntax == 3 && e->values->number != 0)
		fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, e->values->pos,
		     "the first value of a proto3 enum must be zero");
	for (v = e->values; v != NULL; v = v->next) {
		Name *rn;

		if (in_ranges(e->reserved_ranges, v->number))
			fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, v->pos,
			     "the number %d is reserved", (int) v->number);
		for (rn = e->reserved_names; rn != NULL; rn = rn->next)
			if (strcmp(rn->name, v->name) == 0)
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, v->pos,
				     "the name \"%s\" is reserved", v->name);
		if (e->allow_alias)
			continue;
		for (w = e->values; w != v; w = w->next)
			if (w->number == v->number)
				fail(P, PROTOBUF_C_REGISTRY_ERROR_SEMANTIC, v->pos,
				     "\"%s\" and \"%s\" have the same number: set allow_alias to allow it",
				     w->name, v->name);
	}
}

static void
check_all(Parser *P)
{
	Message *m;
	Enum *e;

	for (m = P->messages; m != NULL; m = m->next_all)
		check_message(P, m);
	for (e = P->enums; e != NULL; e = e->next_all)
		check_enum(P, e);
}

/* ------------------------------------------------------------------ */
/* descriptors */

static const ProtobufCFeatures *
get_features(Parser *P, int presence, int repeated)
{
	ProtobufCFeatures want;
	ProtobufCFeatures *f;
	size_t i;
	int proto3 = P->syntax == 3;

	memset(&want, 0, sizeof want);
	want.struct_size = sizeof want;
	want.field_presence = (uint8_t) presence;
	want.enum_type = proto3 ? PROTOBUF_C_ENUM_TYPE_OPEN : PROTOBUF_C_ENUM_TYPE_CLOSED;
	want.repeated_field_encoding = (uint8_t) repeated;
	want.utf8_validation = proto3 ? PROTOBUF_C_UTF8_VALIDATION_VERIFY
				      : PROTOBUF_C_UTF8_VALIDATION_NONE;
	want.message_encoding = PROTOBUF_C_MESSAGE_ENCODING_LENGTH_PREFIXED;
	want.json_format = proto3 ? PROTOBUF_C_JSON_FORMAT_ALLOW
				  : PROTOBUF_C_JSON_FORMAT_LEGACY_BEST_EFFORT;
	for (i = 0; i < P->n_feats; i++)
		if (memcmp(P->feats[i], &want, sizeof want) == 0)
			return P->feats[i];
	f = pnew(P, sizeof *f);
	*f = want;
	if (P->n_feats < sizeof P->feats / sizeof P->feats[0])
		P->feats[P->n_feats++] = f;
	return f;
}

static const ProtobufCFeatures *
file_features(Parser *P)
{
	return get_features(P, P->syntax == 3 ? PROTOBUF_C_FIELD_PRESENCE_IMPLICIT
					      : PROTOBUF_C_FIELD_PRESENCE_EXPLICIT,
			    P->syntax == 3 ? PROTOBUF_C_REPEATED_FIELD_ENCODING_PACKED
					   : PROTOBUF_C_REPEATED_FIELD_ENCODING_EXPANDED);
}

static const ProtobufCFeatures *
field_features(Parser *P, const Field *f)
{
	/* proto3 fields have no presence of their own, whatever they are,
	 * unless `optional` says so; proto2 fields all have */
	int presence = f->label == L_REQUIRED ? PROTOBUF_C_FIELD_PRESENCE_LEGACY_REQUIRED
		       : P->syntax == 3 && f->label != L_OPTIONAL
			 ? PROTOBUF_C_FIELD_PRESENCE_IMPLICIT
			 : PROTOBUF_C_FIELD_PRESENCE_EXPLICIT;
	int packed = f->packed_set ? f->packed : P->syntax == 3;

	return get_features(P, presence,
			    packed ? PROTOBUF_C_REPEATED_FIELD_ENCODING_PACKED
				   : PROTOBUF_C_REPEATED_FIELD_ENCODING_EXPANDED);
}

/* The name as in generated code: each part in CamelCase, joined by "__". */
static char *
c_name_of(Parser *P, const char *full)
{
	char *out = pnew(P, strlen(full) * 2 + 1);
	size_t n = 0;
	const char *p = full;

	while (*p != '\0') {
		const char *dot = strchr(p, '.');
		size_t len = dot != NULL ? (size_t) (dot - p) : strlen(p);
		char *piece;
		size_t pl;

		if (len > 0) {
			piece = camel(P, pstrndup(P, p, len));
			pl = strlen(piece);
			if (n > 0) {
				out[n++] = '_';
				out[n++] = '_';
			}
			memcpy(out + n, piece, pl);
			n += pl;
		}
		p += len + (dot != NULL);
	}
	out[n] = '\0';
	return out;
}

/* FOO_BAR from FooBar, as generated code does for enum values. */
static char *
upper_name_of(Parser *P, const char *full)
{
	char *out = pnew(P, strlen(full) * 3 + 1);
	size_t n = 0;
	const char *p = full;

	while (*p != '\0') {
		const char *dot = strchr(p, '.');
		size_t len = dot != NULL ? (size_t) (dot - p) : strlen(p), i;
		int was_upper = 1;

		if (len > 0 && n > 0) {
			out[n++] = '_';
			out[n++] = '_';
		}
		for (i = 0; i < len; i++) {
			int c = (unsigned char) p[i];
			int is_upper = c >= 'A' && c <= 'Z';

			if (is_upper) {
				if (!was_upper)
					out[n++] = '_';
				out[n++] = (char) c;
			} else {
				out[n++] = (char) ((c >= 'a' && c <= 'z') ? c - 'a' + 'A' : c);
			}
			was_upper = is_upper;
		}
		p += len + (dot != NULL);
	}
	out[n] = '\0';
	return out;
}

static void
type_layout(ProtobufCType t, size_t *size, size_t *align)
{
	switch (t) {
	case PROTOBUF_C_TYPE_INT32: case PROTOBUF_C_TYPE_SINT32:
	case PROTOBUF_C_TYPE_SFIXED32: case PROTOBUF_C_TYPE_UINT32:
	case PROTOBUF_C_TYPE_FIXED32: case PROTOBUF_C_TYPE_ENUM:
		*size = 4;
		*align = ALIGN_OF(int32_t);
		break;
	case PROTOBUF_C_TYPE_FLOAT:
		*size = sizeof(float);
		*align = ALIGN_OF(float);
		break;
	case PROTOBUF_C_TYPE_INT64: case PROTOBUF_C_TYPE_SINT64:
	case PROTOBUF_C_TYPE_SFIXED64: case PROTOBUF_C_TYPE_UINT64:
	case PROTOBUF_C_TYPE_FIXED64:
		*size = 8;
		*align = ALIGN_OF(int64_t);
		break;
	case PROTOBUF_C_TYPE_DOUBLE:
		*size = sizeof(double);
		*align = ALIGN_OF(double);
		break;
	case PROTOBUF_C_TYPE_BOOL:
		*size = sizeof(protobuf_c_boolean);
		*align = ALIGN_OF(protobuf_c_boolean);
		break;
	case PROTOBUF_C_TYPE_STRING: case PROTOBUF_C_TYPE_MESSAGE:
		*size = sizeof(void *);
		*align = ALIGN_OF(void *);
		break;
	case PROTOBUF_C_TYPE_BYTES:
		*size = sizeof(ProtobufCBinaryData);
		*align = ALIGN_OF(ProtobufCBinaryData);
		break;
	default:
		*size = *align = 1;
	}
}

static size_t
place(size_t *off, size_t size, size_t align)
{
	size_t at = (*off + align - 1) & ~(align - 1);

	*off = at + size;
	return at;
}

/* A field's own label, as protoc-gen-c has it in the descriptor. */
static ProtobufCLabel
c_label(const Field *f)
{
	switch (f->label) {
	case L_REPEATED: return PROTOBUF_C_LABEL_REPEATED;
	case L_REQUIRED: return PROTOBUF_C_LABEL_REQUIRED;
	case L_IMPLICIT: return PROTOBUF_C_LABEL_NONE;
	default: return PROTOBUF_C_LABEL_OPTIONAL;
	}
}

/* Where the members of a message are in memory, as pack and unpack use them. */
static size_t
layout_message(Parser *P, Message *m)
{
	size_t off = sizeof(ProtobufCMessage);
	Field *f;
	Oneof *o;

	(void) P;
	for (f = m->fields; f != NULL; f = f->next) {
		size_t size, align;

		type_layout(f->ptype, &size, &align);
		if (f->oneof != NULL) {
			o = f->oneof;
			if (!o->placed) {
				size_t usize = 0, ualign = 1;
				Field *g;

				for (g = m->fields; g != NULL; g = g->next) {
					size_t gs, ga;

					if (g->oneof != o)
						continue;
					type_layout(g->ptype, &gs, &ga);
					if (gs > usize)
						usize = gs;
					if (ga > ualign)
						ualign = ga;
				}
				o->case_off = place(&off, 4, ALIGN_OF(uint32_t));
				o->union_off = place(&off, usize, ualign);
				o->placed = 1;
			}
			f->qoff = o->case_off;
			f->off = o->union_off;
		} else if (f->label == L_REPEATED) {
			f->qoff = place(&off, sizeof(size_t), ALIGN_OF(size_t));
			f->off = place(&off, sizeof(void *), ALIGN_OF(void *));
		} else {
			f->qoff = 0;
			if (f->label == L_OPTIONAL && f->ptype != PROTOBUF_C_TYPE_MESSAGE &&
			    f->ptype != PROTOBUF_C_TYPE_STRING)
				f->qoff = place(&off, sizeof(protobuf_c_boolean),
						ALIGN_OF(protobuf_c_boolean));
			f->off = place(&off, size, align);
		}
	}
	return (off + 15) & ~(size_t) 15;
}

typedef struct {
	const char *name;
	unsigned index;
} NameIndex;

static int
cmp_name_index(const void *a, const void *b)
{
	const NameIndex *x = a, *y = b;

	return strcmp(x->name, y->name);
}

static void
build_message(Parser *P, Message *m)
{
	ProtobufCMessageDescriptor *d = m->desc;
	Field **sorted, *f;
	ProtobufCFieldDescriptor *fds;
	NameIndex *names;
	ProtobufCIntRange *ranges;
	size_t n = m->n_fields, i, n_ranges = 0;
	unsigned *by_name;

	d->sizeof_message = layout_message(P, m);
	d->n_fields = (unsigned) n;
	if (n == 0)
		return;
	sorted = pnew(P, n * sizeof *sorted);
	for (f = m->fields, i = 0; f != NULL; f = f->next)
		sorted[i++] = f;
	qsort(sorted, n, sizeof *sorted, cmp_number);
	fds = pnew(P, n * sizeof *fds);
	names = pnew(P, n * sizeof *names);
	by_name = pnew(P, n * sizeof *by_name);
	ranges = pnew(P, (n + 1) * sizeof *ranges);
	for (i = 0; i < n; i++) {
		ProtobufCFieldDescriptor *fd = &fds[i];
		int packed;

		f = sorted[i];
		fd->name = f->name;
		fd->id = f->number;
		fd->label = c_label(f);
		fd->type = f->ptype;
		fd->quantifier_offset = (unsigned) f->qoff;
		fd->offset = (unsigned) f->off;
		if (f->ptype == PROTOBUF_C_TYPE_MESSAGE)
			fd->descriptor = f->rmsg != NULL ? (const void *) f->rmsg->desc
							 : (const void *) f->xmsg;
		else if (f->ptype == PROTOBUF_C_TYPE_ENUM)
			fd->descriptor = f->renum != NULL ? (const void *) f->renum->desc
							  : (const void *) f->xenum;
		/* the default: the one given, the empty string of proto3 fields
		 * without presence, or the first value of a proto2 enum */
		if (f->defptr != NULL)
			fd->default_value = f->defptr;
		else if (f->ptype == PROTOBUF_C_TYPE_STRING &&
			 (f->label == L_IMPLICIT || (P->syntax == 3 && f->label == L_REPEATED)))
			fd->default_value = protobuf_c_empty_string;
		else if (f->ptype == PROTOBUF_C_TYPE_ENUM && P->syntax == 2 &&
			 f->label != L_REPEATED) {
			int32_t *first = pnew(P, 4);

			if (f->renum != NULL)
				*first = f->renum->values->number;
			else if (f->xenum != NULL && f->xenum->n_values > 0)
				*first = f->xenum->values[0].value;
			fd->default_value = first;
		}
		packed = f->label == L_REPEATED && packable(f->ptype) &&
			 (f->packed_set ? f->packed : P->syntax == 3);
		fd->flags = (packed ? PROTOBUF_C_FIELD_FLAG_PACKED : 0) |
			    (f->deprecated ? PROTOBUF_C_FIELD_FLAG_DEPRECATED : 0) |
			    (f->oneof != NULL ? PROTOBUF_C_FIELD_FLAG_ONEOF : 0) |
			    (f->is_map ? PROTOBUF_C_FIELD_FLAG_MAP : 0);
		fd->features = field_features(P, f);
		/* a json_name that is what would be derived is not recorded */
		if (f->json_name != NULL) {
			const char *c = camel(P, f->name);
			char *lower = pstrdup(P, c);

			if (lower[0] >= 'A' && lower[0] <= 'Z')
				lower[0] = (char) (lower[0] - 'A' + 'a');
			if (strcmp(lower, f->json_name) != 0)
				fd->json_name = f->json_name;
		}
		names[i].name = f->name;
		names[i].index = (unsigned) i;
		if (i == 0 || f->number != sorted[i - 1]->number + 1) {
			ranges[n_ranges].start_value = (int) f->number;
			ranges[n_ranges].orig_index = (unsigned) i;
			n_ranges++;
		}
	}
	ranges[n_ranges].start_value = 0;
	ranges[n_ranges].orig_index = (unsigned) n;
	qsort(names, n, sizeof *names, cmp_name_index);
	for (i = 0; i < n; i++)
		by_name[i] = names[i].index;
	d->fields = fds;
	d->fields_sorted_by_name = by_name;
	d->n_field_ranges = (unsigned) n_ranges;
	d->field_ranges = ranges;
}

typedef struct {
	const EnumValue *v;
	unsigned order;
} ValueOrder;

static int
cmp_value_order(const void *a, const void *b)
{
	const ValueOrder *x = a, *y = b;

	if (x->v->number != y->v->number)
		return x->v->number < y->v->number ? -1 : 1;
	return x->order < y->order ? -1 : x->order > y->order;
}

static void
build_enum(Parser *P, Enum *e)
{
	ProtobufCEnumDescriptor *d = e->desc;
	size_t n = e->n_values, i, n_unique = 0, n_ranges = 0;
	ValueOrder *ord = pnew(P, n * sizeof *ord);
	ProtobufCEnumValue *values = pnew(P, n * sizeof *values);
	ProtobufCEnumValueIndex *by_name = pnew(P, n * sizeof *by_name);
	ProtobufCIntRange *ranges = pnew(P, (n + 1) * sizeof *ranges);
	unsigned *final_of = pnew(P, n * sizeof *final_of);
	const EnumValue *v;
	char *upper = upper_name_of(P, e->full_name);

	for (v = e->values, i = 0; v != NULL; v = v->next, i++) {
		ord[i].v = v;
		ord[i].order = (unsigned) i;
	}
	qsort(ord, n, sizeof *ord, cmp_value_order);
	/* one entry per distinct number, the first one defined; aliases point to it */
	for (i = 0; i < n; i++) {
		if (i == 0 || ord[i].v->number != ord[i - 1].v->number) {
			ProtobufCEnumValue *ev = &values[n_unique];
			const char *vn = ord[i].v->name;
			char *cn = pnew(P, strlen(upper) + 2 + strlen(vn) + 1);

			snprintf(cn, strlen(upper) + 2 + strlen(vn) + 1, "%s__%s", upper, vn);
			ev->name = vn;
			ev->c_name = cn;
			ev->value = ord[i].v->number;
			if (n_unique == 0 || ev->value != values[n_unique - 1].value + 1) {
				ranges[n_ranges].start_value = ev->value;
				ranges[n_ranges].orig_index = (unsigned) n_unique;
				n_ranges++;
			}
			n_unique++;
		}
		final_of[ord[i].order] = (unsigned) (n_unique - 1);
	}
	ranges[n_ranges].start_value = 0;
	ranges[n_ranges].orig_index = (unsigned) n_unique;
	for (v = e->values, i = 0; v != NULL; v = v->next, i++) {
		by_name[i].name = v->name;
		by_name[i].index = final_of[i];
	}
	qsort(by_name, n, sizeof *by_name, cmp_name_index);
	d->n_values = (unsigned) n_unique;
	d->values = values;
	d->n_value_names = (unsigned) n;
	d->values_by_name = by_name;
	d->n_value_ranges = (unsigned) n_ranges;
	d->value_ranges = ranges;
	d->features = file_features(P);
}

static void
build_all(Parser *P)
{
	Message *m;
	Enum *e;

	for (m = P->messages; m != NULL; m = m->next_all) {
		ProtobufCMessageDescriptor *d = pnew(P, sizeof *d);

		d->magic = PROTOBUF_C__MESSAGE_DESCRIPTOR_MAGIC;
		d->name = m->full_name;
		d->short_name = m->name;
		d->c_name = c_name_of(P, m->full_name);
		d->package_name = P->package;
		d->features = file_features(P);
		m->desc = d;
	}
	for (e = P->enums; e != NULL; e = e->next_all) {
		ProtobufCEnumDescriptor *d = pnew(P, sizeof *d);

		d->magic = PROTOBUF_C__ENUM_DESCRIPTOR_MAGIC;
		d->name = e->full_name;
		d->short_name = e->name;
		d->c_name = c_name_of(P, e->full_name);
		d->package_name = P->package;
		e->desc = d;
	}
	for (m = P->messages; m != NULL; m = m->next_all)
		build_message(P, m);
	for (e = P->enums; e != NULL; e = e->next_all)
		build_enum(P, e);
	/* the initial state of a message of each type, which init copies: made
	 * by init itself from the defaults of the fields (the descriptor has
	 * no image or init function yet) */
	for (m = P->messages; m != NULL; m = m->next_all) {
		void *image = pnew(P, m->desc->sizeof_message);

		protobuf_c_message_init(m->desc, image);
		m->desc->default_instance = image;
	}
	P->built = 1;
}

/* ------------------------------------------------------------------ */
/* the registry */

static void
register_all(Parser *P)
{
	Message *m;
	Enum *e;

	if (P->registry == NULL)
		return;
	/* look for every conflict before anything is added */
	for (m = P->messages; m != NULL; m = m->next_all)
		if (protobuf_c_registry_find_message(P->registry, m->full_name) != NULL ||
		    protobuf_c_registry_find_enum(P->registry, m->full_name) != NULL ||
		    protobuf_c_registry_find_service(P->registry, m->full_name) != NULL)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_CONFLICT, m->pos,
			     "\"%s\" is already defined in the registry", m->full_name);
	for (e = P->enums; e != NULL; e = e->next_all)
		if (protobuf_c_registry_find_message(P->registry, e->full_name) != NULL ||
		    protobuf_c_registry_find_enum(P->registry, e->full_name) != NULL ||
		    protobuf_c_registry_find_service(P->registry, e->full_name) != NULL)
			fail(P, PROTOBUF_C_REGISTRY_ERROR_CONFLICT, e->pos,
			     "\"%s\" is already defined in the registry", e->full_name);
	/* the registry keeps the descriptors alive from here on */
	if (!protobuf_c_registry__adopt(P->registry, P->arena, arena_destroy)) {
		Pos pos = { 0, 1, 1 };

		fail(P, PROTOBUF_C_REGISTRY_ERROR_NOMEM, pos, "out of memory");
	}
	P->adopted = 1;
	for (m = P->messages; m != NULL; m = m->next_all)
		if (!protobuf_c_registry_add_message(P->registry, m->desc))
			fail(P, PROTOBUF_C_REGISTRY_ERROR_NOMEM, m->pos, "%s",
			     protobuf_c_registry_error(P->registry));
	for (e = P->enums; e != NULL; e = e->next_all)
		if (!protobuf_c_registry_add_enum(P->registry, e->desc))
			fail(P, PROTOBUF_C_REGISTRY_ERROR_NOMEM, e->pos, "%s",
			     protobuf_c_registry_error(P->registry));
}

static void
run(Parser *P)
{
	parse_file(P);
	collect_symbols(P);
	resolve_all(P);
	check_all(P);
	build_all(P);
	register_all(P);
}

static void *
sys_alloc(void *data, size_t size)
{
	(void) data;
	return malloc(size);
}

static void
sys_free(void *data, void *p)
{
	(void) data;
	free(p);
}

static ProtobufCAllocator sys_allocator = { sys_alloc, sys_free, NULL };

void
protobuf_c_registry_result_clear(ProtobufCRegistryResult *r)
{
	ProtobufCAllocator *a;

	if (r == NULL)
		return;
	a = r->allocator_ != NULL ? r->allocator_ : &sys_allocator;
	if (r->messages != NULL)
		a->free(a->allocator_data, (void *) r->messages);
	if (r->enums != NULL)
		a->free(a->allocator_data, (void *) r->enums);
	if (r->arena_ != NULL)
		arena_destroy(r->arena_);
	memset(r, 0, sizeof *r);
}

protobuf_c_boolean
protobuf_c_registry_parse_proto_string(ProtobufCRegistry *registry, size_t str_len,
				       const char *str, ProtobufCRegistryResult *result)
{
	ProtobufCRegistryResult local;
	ProtobufCAllocator *a = registry != NULL ? protobuf_c_registry__allocator(registry)
						 : &sys_allocator;
	Arena *ar;
	Parser *P;
	int ok;

	if (result == NULL)
		result = &local;
	memset(result, 0, sizeof *result);
	result->allocator_ = a;
	result->line = result->column = 1;
	ar = a->alloc(a->allocator_data, sizeof *ar);
	if (ar == NULL) {
		result->code = PROTOBUF_C_REGISTRY_ERROR_NOMEM;
		snprintf(result->message, sizeof result->message, "out of memory");
		goto done;
	}
	ar->a = a;
	ar->chunks = NULL;
	P = arena_alloc(ar, sizeof *P);
	if (P == NULL) {
		arena_destroy(ar);
		result->code = PROTOBUF_C_REGISTRY_ERROR_NOMEM;
		snprintf(result->message, sizeof result->message, "out of memory");
		goto done;
	}
	P->arena = ar;
	P->registry = registry;
	P->in = str != NULL ? str : "";
	P->len = str != NULL ? str_len : 0;
	P->line = P->col = 1;
	P->syntax = 2;
	P->package = "";
	P->messages_tail = &P->messages;
	P->enums_tail = &P->enums;

	if (setjmp(P->jb) == 0) {
		run(P);
		ok = 1;
	} else {
		ok = 0;
	}
	if (P->built) {
		/* arrays of what was made, for the result */
		Message *m;
		Enum *e;
		size_t i;

		if (P->n_messages > 0)
			result->messages = a->alloc(a->allocator_data,
						    P->n_messages * sizeof *result->messages);
		if (P->n_enums > 0)
			result->enums = a->alloc(a->allocator_data,
						 P->n_enums * sizeof *result->enums);
		if ((P->n_messages > 0 && result->messages == NULL) ||
		    (P->n_enums > 0 && result->enums == NULL)) {
			if (ok) {
				ok = 0;
				P->code = PROTOBUF_C_REGISTRY_ERROR_NOMEM;
				snprintf(P->emsg, sizeof P->emsg, "out of memory");
			}
			if (result->messages != NULL)
				a->free(a->allocator_data, (void *) result->messages);
			if (result->enums != NULL)
				a->free(a->allocator_data, (void *) result->enums);
			result->messages = NULL;
			result->enums = NULL;
		} else {
			for (m = P->messages, i = 0; m != NULL; m = m->next_all)
				((const ProtobufCMessageDescriptor **) result->messages)[i++] = m->desc;
			result->n_messages = P->n_messages;
			for (e = P->enums, i = 0; e != NULL; e = e->next_all)
				((const ProtobufCEnumDescriptor **) result->enums)[i++] = e->desc;
			result->n_enums = P->n_enums;
		}
	}
	if (!ok) {
		result->code = P->code;
		result->line = P->epos.line;
		result->column = P->epos.col;
		result->byte_offset = P->epos.off;
		snprintf(result->message, sizeof result->message, "%s", P->emsg);
	} else {
		result->line = result->column = 0;
	}
	if (!P->adopted) {
		if (ok || (P->built && result->n_messages + result->n_enums > 0))
			result->arena_ = ar;	/* the descriptors stay with the result */
		else
			arena_destroy(ar);
	}
done:
	ok = result->code == PROTOBUF_C_REGISTRY_OK;
	if (result == &local)
		protobuf_c_registry_result_clear(result);
	return ok;
}
