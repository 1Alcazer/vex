#ifndef VEX_COMPILER_INTERNAL_H
#define VEX_COMPILER_INTERNAL_H

#include "vex.h"

typedef enum {
    TOK_EOF = 0,
    TOK_NEWLINE,
    TOK_INDENT,
    TOK_DEDENT,

    TOK_INT,
    TOK_FLOAT,
    TOK_STR,
    TOK_IDENT,

    /* Punctuation */
    TOK_LPAREN, TOK_RPAREN,
    TOK_LBRACK, TOK_RBRACK,
    TOK_LBRACE, TOK_RBRACE,
    TOK_COMMA, TOK_DOT, TOK_COLON, TOK_SEMI,
    TOK_QUESTION, TOK_ARROW, TOK_FATARROW,
    TOK_DOTDOT, TOK_DOTDOTEQ, TOK_COLONCOLON,
    TOK_HASH, TOK_BANG_MACRO,

    /* Operators */
    TOK_PLUS, TOK_MINUS, TOK_STAR, TOK_SLASH, TOK_DSLASH,
    TOK_PERCENT, TOK_DSTAR,
    TOK_PLUSPLUS, TOK_MINUSMINUS,
    TOK_ASSIGN, TOK_COLONEQ,
    TOK_PLUSEQ, TOK_MINUSEQ, TOK_STAREQ, TOK_SLASHEQ, TOK_DSLASHEQ, TOK_PERCENTEQ,
    TOK_AMPEQ, TOK_PIPEEQ, TOK_CARETEQ, TOK_SHLEQ, TOK_SHREQ,
    TOK_EQ, TOK_NE, TOK_LT, TOK_LE, TOK_GT, TOK_GE,
    TOK_ANDAND, TOK_OROR, TOK_BANG,
    TOK_AMP, TOK_PIPE, TOK_CARET, TOK_TILDE, TOK_SHL, TOK_SHR,
    TOK_CONCAT, /* .. in Lua when spaced or string concat */

    /* Keywords */
    TOK_KW_DEF, TOK_KW_FUNCTION, TOK_KW_FN,
    TOK_KW_LOCAL, TOK_KW_LET, TOK_KW_CONST, TOK_KW_VAR, TOK_KW_MUT,
    TOK_KW_IF, TOK_KW_ELIF, TOK_KW_ELSEIF, TOK_KW_ELSE,
    TOK_KW_THEN, TOK_KW_END, TOK_KW_DO,
    TOK_KW_WHILE, TOK_KW_FOR, TOK_KW_IN, TOK_KW_OF,
    TOK_KW_REPEAT, TOK_KW_UNTIL, TOK_KW_LOOP,
    TOK_KW_SWITCH, TOK_KW_CASE, TOK_KW_DEFAULT,
    TOK_KW_RETURN, TOK_KW_BREAK, TOK_KW_CONTINUE, TOK_KW_PASS,
    TOK_KW_ASSERT, TOK_KW_TRUE, TOK_KW_FALSE, TOK_KW_NONE,
    TOK_KW_AND, TOK_KW_OR, TOK_KW_NOT,
    TOK_KW_PRINT, TOK_KW_PRINTLN, TOK_KW_PUTS, TOK_KW_ECHO,
    TOK_KW_TYPE, TOK_KW_STRUCT, TOK_KW_CLASS, TOK_KW_VOID,
    TOK_KW_FUNC, TOK_KW_FUN, TOK_KW_VAL, TOK_KW_ELSIF,
    TOK_KW_IMPORT, TOK_KW_PACKAGE, TOK_KW_USING
} VexTokKind;

typedef struct {
    VexTokKind  kind;
    const char *start;
    uint32_t    len;
    uint32_t    line;
    int64_t     ival;
    double      fval;
    bool        is_fstring;
    bool        is_macro; /* println!, assert!, assert_eq!, vec! */
} VexTok;

typedef struct {
    VexTok  *tokens;
    uint32_t count;
    uint32_t cap;
} VexTokList;

bool vex_lex(VexArena *a, const char *src, size_t len, VexLang lang, VexTokList *out, char *err_buf, size_t err_cap);

#endif /* VEX_COMPILER_INTERNAL_H */
