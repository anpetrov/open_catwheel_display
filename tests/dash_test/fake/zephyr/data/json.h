/*
 * Host-side stand-in for <zephyr/data/json.h>, mirroring
 * zephyr/include/zephyr/data/json.h member for member (including the
 * Z_ALIGN_SHIFT(struct_) quirk in JSON_OBJ_DESCR_PRIM) so the descriptor
 * table in dashboard.c is laid out and read the same way on the host as
 * on the target. Only what the dashboard parser needs is present.
 */
#ifndef FAKE_ZEPHYR_DATA_JSON_H
#define FAKE_ZEPHYR_DATA_JSON_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum json_tokens {
	JSON_TOK_NONE = '_',
	JSON_TOK_OBJECT_START = '{',
	JSON_TOK_OBJECT_END = '}',
	JSON_TOK_ARRAY_START = '[',
	JSON_TOK_ARRAY_END = ']',
	JSON_TOK_STRING = '"',
	JSON_TOK_STRING_BUF = 's',
	JSON_TOK_COLON = ':',
	JSON_TOK_COMMA = ',',
	JSON_TOK_NUMBER = '0',
	JSON_TOK_FLOAT = '1',
	JSON_TOK_OPAQUE = '2',
	JSON_TOK_OBJ_ARRAY = '3',
	JSON_TOK_ENCODED_OBJ = '4',
	JSON_TOK_INT64 = '5',
	JSON_TOK_UINT64 = '6',
	JSON_TOK_FLOAT_FP = '7',
	JSON_TOK_DOUBLE_FP = '8',
	JSON_TOK_INT = 'i',
	JSON_TOK_UINT = 'u',
	JSON_TOK_TRUE = 't',
	JSON_TOK_FALSE = 'f',
	JSON_TOK_MIXED_ARRAY = 'm',
	JSON_TOK_NULL = 'n',
	JSON_TOK_ERROR = '!',
	JSON_TOK_EOF = '\0',
};

/* Borrowed slice of the payload; no copy, no added NUL. */
struct json_obj_token {
	char *start;
	size_t length;
};

struct json_obj_descr {
	const char *field_name;
	uint32_t align_shift : 2;
	uint32_t field_name_len : 7;
	uint32_t type : 7;
	uint32_t offset : 16;

	union {
		struct {
			const struct json_obj_descr *sub_descr;
			size_t sub_descr_len;
		} object;
		struct {
			const struct json_obj_descr *element_descr;
			size_t n_elements;
		} array;
		struct {
			size_t size;
		} field;
	};
};

#define Z_ALIGN_SHIFT(type)	(__alignof__(type) == 1 ? 0 : \
				 __alignof__(type) == 2 ? 1 : \
				 __alignof__(type) == 4 ? 2 : 3)

#define SIZEOF_FIELD(type_, member_) sizeof((((type_ *)0)->member_))

#define JSON_OBJ_DESCR_PRIM(struct_, field_name_, type_)                       \
	{                                                                      \
		.field_name = (#field_name_),                                  \
		.align_shift = Z_ALIGN_SHIFT(struct_),                         \
		.field_name_len = sizeof(#field_name_) - 1,                    \
		.type = type_,                                                 \
		.offset = offsetof(struct_, field_name_),                      \
		.field = {                                                     \
			.size = SIZEOF_FIELD(struct_, field_name_)             \
		},                                                             \
	}

int64_t json_obj_parse(char *json, size_t len,
		       const struct json_obj_descr *descr, size_t descr_len,
		       void *val);

#ifdef __cplusplus
}
#endif

#endif /* FAKE_ZEPHYR_DATA_JSON_H */
