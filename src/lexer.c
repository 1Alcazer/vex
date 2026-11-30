#include "compiler_internal.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const char *vex_lang_name(VexLang lang) {
    switch (lang) {
        case VEX_LANG_AUTO:   return "auto";
        case VEX_LANG_PY:     return "py";
        case VEX_LANG_JS:     return "js";
        case VEX_LANG_C:      return "c";
        case VEX_LANG_CPP:    return "cpp";
        case VEX_LANG_LUA:    return "lua";
        case VEX_LANG_RUST:   return "rust";
        case VEX_LANG_GO:     return "go";
        case VEX_LANG_RUBY:   return "ruby";
        case VEX_LANG_JAVA:   return "java";
        case VEX_LANG_KOTLIN: return "kotlin";
        case VEX_LANG_CSHARP: return "cs";
        case VEX_LANG_ZIG:    return "zig";
        case VEX_LANG_SH:     return "sh";
        case VEX_LANG_MATH:   return "math";
        case VEX_LANG_VEX:    return "vex";
        default:              return "unknown";
    }
}

VexLang vex_detect_lang(const char *filename, const char *src, size_t len) {
    if (filename) {
        const char *dot = strrchr(filename, '.');
        if (dot) {
            if (strcmp(dot, ".py") == 0) return VEX_LANG_PY;
            if (strcmp(dot, ".js") == 0 || strcmp(dot, ".mjs") == 0 || strcmp(dot, ".ts") == 0) return VEX_LANG_JS;
            if (strcmp(dot, ".c") == 0 || strcmp(dot, ".h") == 0) return VEX_LANG_C;
            if (strcmp(dot, ".cpp") == 0 || strcmp(dot, ".cc") == 0 || strcmp(dot, ".cxx") == 0 || strcmp(dot, ".hpp") == 0) return VEX_LANG_CPP;
            if (strcmp(dot, ".lua") == 0) return VEX_LANG_LUA;
            if (strcmp(dot, ".rs") == 0) return VEX_LANG_RUST;
            if (strcmp(dot, ".go") == 0) return VEX_LANG_GO;
            if (strcmp(dot, ".rb") == 0) return VEX_LANG_RUBY;
            if (strcmp(dot, ".java") == 0) return VEX_LANG_JAVA;
            if (strcmp(dot, ".kt") == 0 || strcmp(dot, ".kts") == 0) return VEX_LANG_KOTLIN;
            if (strcmp(dot, ".cs") == 0) return VEX_LANG_CSHARP;
            if (strcmp(dot, ".zig") == 0) return VEX_LANG_ZIG;
            if (strcmp(dot, ".sh") == 0 || strcmp(dot, ".bash") == 0) return VEX_LANG_SH;
            if (strcmp(dot, ".math") == 0 || strcmp(dot, ".tex") == 0) return VEX_LANG_MATH;
            if (strcmp(dot, ".vex") == 0) return VEX_LANG_VEX;
        }
    }
    if (!src || len == 0) return VEX_LANG_PY;

    if (strncmp(src, "#!/bin/", 7) == 0 || strncmp(src, "#!/usr/bin/env bash", 19) == 0 ||
        strncmp(src, "#!/usr/bin/env sh", 17) == 0 || strstr(src, "$((")) return VEX_LANG_SH;
    if (strstr(src, "package main") || strstr(src, "fmt.Print") || strstr(src, ":=")) return VEX_LANG_GO;
    if (strstr(src, "std::cout") || strstr(src, "<iostream>") || strstr(src, "using namespace std")) return VEX_LANG_CPP;
    if (strstr(src, "#include") || strstr(src, "printf(") || strstr(src, "int main(")) return VEX_LANG_C;
    if (strstr(src, "System.out.print") || strstr(src, "public static void main")) return VEX_LANG_JAVA;
    if (strstr(src, "Console.WriteLine") || strstr(src, "static int Main(")) return VEX_LANG_CSHARP;
    if (strstr(src, "std.debug.print") || strstr(src, "@import(\"std\")") || strstr(src, "pub fn ")) return VEX_LANG_ZIG;
    if (strstr(src, "fun main(") || strstr(src, "println(")) return VEX_LANG_KOTLIN;
    if (strstr(src, "println!(") || strstr(src, "fn main(") || strstr(src, "let mut ")) return VEX_LANG_RUST;
    if (strstr(src, "console.log") || strstr(src, "function ") || strstr(src, "=>")) return VEX_LANG_JS;
    if (strstr(src, "\\frac") || strstr(src, "\\sqrt") || strstr(src, "\\binom") || strstr(src, "\\boxed")) return VEX_LANG_MATH;
    if (strstr(src, "local ") || strstr(src, "elseif ") || strstr(src, "~=")) return VEX_LANG_LUA;
    if (strstr(src, "puts ") || strstr(src, "elsif ")) return VEX_LANG_RUBY;
    if (strstr(src, "def ") || strstr(src, "elif ") || strstr(src, "range(") || strstr(src, "print(")) return VEX_LANG_PY;
    if (strchr(src, '{') && strchr(src, ';')) {
        if (strstr(src, "fn ")) return VEX_LANG_RUST;
        if (strstr(src, "let ") || strstr(src, "const ") || strstr(src, "var ")) return VEX_LANG_JS;
        return VEX_LANG_C;
    }
    if (strstr(src, "then") && strstr(src, "end")) return VEX_LANG_LUA;
    return VEX_LANG_PY;
}

static void push_tok(VexArena *a, VexTokList *list, VexTok t) {
    if (list->count >= list->cap) {
        uint32_t nc = list->cap ? list->cap * 2 : 256;
        VexTok *nt = (VexTok *)vex_arena_alloc(a, nc * sizeof(VexTok), 8);
        if (!nt) return;
        if (list->count > 0 && list->tokens) memcpy(nt, list->tokens, list->count * sizeof(VexTok));
        list->tokens = nt;
        list->cap = nc;
    }
    list->tokens[list->count++] = t;
}

static bool kw_eq(const char *s, uint32_t len, const char *kw) {
    return strlen(kw) == len && memcmp(s, kw, len) == 0;
}

static VexTokKind classify_ident(const char *s, uint32_t len, VexLang lang) {
    if (kw_eq(s, len, "def")) return TOK_KW_DEF;
    if (kw_eq(s, len, "function")) return TOK_KW_FUNCTION;
    if (kw_eq(s, len, "fn")) return TOK_KW_FN;
    if (kw_eq(s, len, "local")) return TOK_KW_LOCAL;
    if (kw_eq(s, len, "let")) return TOK_KW_LET;
    if (kw_eq(s, len, "const")) return TOK_KW_CONST;
    if (kw_eq(s, len, "var")) return TOK_KW_VAR;
    if (kw_eq(s, len, "mut")) return TOK_KW_MUT;
    if (kw_eq(s, len, "if")) return TOK_KW_IF;
    if (kw_eq(s, len, "elif")) return TOK_KW_ELIF;
    if (kw_eq(s, len, "elseif")) return TOK_KW_ELSEIF;
    if (kw_eq(s, len, "else")) return TOK_KW_ELSE;
    if (kw_eq(s, len, "then")) return TOK_KW_THEN;
    if (kw_eq(s, len, "end")) return TOK_KW_END;
    if (kw_eq(s, len, "do")) return TOK_KW_DO;
    if (kw_eq(s, len, "while")) return TOK_KW_WHILE;
    if (kw_eq(s, len, "for")) return TOK_KW_FOR;
    if (kw_eq(s, len, "in")) return TOK_KW_IN;
    if (kw_eq(s, len, "of")) return TOK_KW_OF;
    if (kw_eq(s, len, "repeat")) return TOK_KW_REPEAT;
    if (kw_eq(s, len, "until")) return TOK_KW_UNTIL;
    if (kw_eq(s, len, "loop")) return TOK_KW_LOOP;
    if (kw_eq(s, len, "switch")) return TOK_KW_SWITCH;
    if (kw_eq(s, len, "case")) return TOK_KW_CASE;
    if (kw_eq(s, len, "default")) return TOK_KW_DEFAULT;
    if (kw_eq(s, len, "return")) return TOK_KW_RETURN;
    if (kw_eq(s, len, "break")) return TOK_KW_BREAK;
    if (kw_eq(s, len, "continue")) return TOK_KW_CONTINUE;
    if (kw_eq(s, len, "pass")) return TOK_KW_PASS;
    if (kw_eq(s, len, "assert")) return TOK_KW_ASSERT;
    if (kw_eq(s, len, "true") || kw_eq(s, len, "True")) return TOK_KW_TRUE;
    if (kw_eq(s, len, "false") || kw_eq(s, len, "False")) return TOK_KW_FALSE;
    if (kw_eq(s, len, "None") || kw_eq(s, len, "none") || kw_eq(s, len, "null") || kw_eq(s, len, "nil") || kw_eq(s, len, "undefined")) return TOK_KW_NONE;
    if (kw_eq(s, len, "and")) return TOK_KW_AND;
    if (kw_eq(s, len, "or")) return TOK_KW_OR;
    if (kw_eq(s, len, "not")) return TOK_KW_NOT;
    if (kw_eq(s, len, "print")) return TOK_KW_PRINT;
    if (kw_eq(s, len, "println")) return TOK_KW_PRINTLN;
    if (kw_eq(s, len, "puts")) return TOK_KW_PUTS;
    if (kw_eq(s, len, "echo")) return TOK_KW_ECHO;
    if (kw_eq(s, len, "func")) return TOK_KW_FUNC;
    if (kw_eq(s, len, "fun")) return TOK_KW_FUN;
    if (kw_eq(s, len, "val")) return TOK_KW_VAL;
    if (kw_eq(s, len, "elsif")) return TOK_KW_ELSIF;
    if (kw_eq(s, len, "import") || kw_eq(s, len, "from")) return TOK_KW_IMPORT;
    if (kw_eq(s, len, "package")) return TOK_KW_PACKAGE;
    if (kw_eq(s, len, "using")) return TOK_KW_USING;
    if (kw_eq(s, len, "class")) return TOK_KW_CLASS;
    if (lang == VEX_LANG_C || lang == VEX_LANG_CPP || lang == VEX_LANG_JAVA || lang == VEX_LANG_CSHARP) {
        if (kw_eq(s, len, "int") || kw_eq(s, len, "long") || kw_eq(s, len, "short") ||
            kw_eq(s, len, "char") || kw_eq(s, len, "float") || kw_eq(s, len, "double") ||
            kw_eq(s, len, "bool") || kw_eq(s, len, "boolean") || kw_eq(s, len, "unsigned") ||
            kw_eq(s, len, "signed") || kw_eq(s, len, "size_t") || kw_eq(s, len, "int64_t") ||
            kw_eq(s, len, "uint64_t") || kw_eq(s, len, "int32_t") || kw_eq(s, len, "uint32_t") ||
            kw_eq(s, len, "static") || kw_eq(s, len, "inline") || kw_eq(s, len, "auto") ||
            kw_eq(s, len, "public") || kw_eq(s, len, "private") || kw_eq(s, len, "String") ||
            kw_eq(s, len, "string")) {
            return TOK_KW_TYPE;
        }
        if (kw_eq(s, len, "void")) return TOK_KW_VOID;
        if (kw_eq(s, len, "struct")) return TOK_KW_STRUCT;
    }
    if (lang == VEX_LANG_JS) {
        if (kw_eq(s, len, "interface") || kw_eq(s, len, "type")) return TOK_KW_STRUCT;
    }
    return TOK_IDENT;
}

typedef struct {
    char name[64];
    int64_t val;
    bool is_num;
} CMacro;

bool vex_lex(VexArena *a, const char *src, size_t len, VexLang lang, VexTokList *out, char *err_buf, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    uint32_t line = 1;
    size_t i = 0;
    int bracket_depth = 0;

    int indent_stack[128];
    int indent_top = 0;
    indent_stack[0] = 0;
    bool at_line_start = (lang == VEX_LANG_PY);

    CMacro macros[64];
    int nmacros = 0;

    while (i < len) {
        if (lang == VEX_LANG_PY && at_line_start && bracket_depth == 0) {
            int spaces = 0;
            size_t j = i;
            while (j < len && (src[j] == ' ' || src[j] == '\t')) {
                spaces += (src[j] == '\t') ? 4 : 1;
                j++;
            }
            if (j < len && (src[j] == '\r' || src[j] == '\n')) {
                if (src[j] == '\r' && j + 1 < len && src[j + 1] == '\n') j += 2;
                else j++;
                line++;
                i = j;
                continue;
            }
            if (j < len && src[j] == '#') {
                while (j < len && src[j] != '\n') j++;
                i = j;
                continue;
            }
            if (j >= len) { i = j; break; }
            i = j;
            at_line_start = false;
            int cur_ind = indent_stack[indent_top];
            if (spaces > cur_ind) {
                if (indent_top + 1 >= 128) {
                    snprintf(err_buf, err_cap, "line %u: indentation too deep", line);
                    return false;
                }
                indent_stack[++indent_top] = spaces;
                push_tok(a, out, (VexTok){ .kind = TOK_INDENT, .line = line });
            } else {
                while (indent_top > 0 && spaces < indent_stack[indent_top]) {
                    indent_top--;
                    push_tok(a, out, (VexTok){ .kind = TOK_DEDENT, .line = line });
                }
                if (spaces != indent_stack[indent_top]) {
                    snprintf(err_buf, err_cap, "line %u: inconsistent indentation", line);
                    return false;
                }
            }
            continue;
        }

        char c = src[i];
        if (c == ' ' || c == '\t' || c == '\r') { i++; continue; }
        if (c == '\n') {
            if ((lang == VEX_LANG_PY || lang == VEX_LANG_RUBY || lang == VEX_LANG_SH || lang == VEX_LANG_GO) && bracket_depth == 0) {
                if (out->count > 0 && out->tokens[out->count - 1].kind != TOK_NEWLINE &&
                    out->tokens[out->count - 1].kind != TOK_INDENT &&
                    out->tokens[out->count - 1].kind != TOK_DEDENT) {
                    push_tok(a, out, (VexTok){ .kind = TOK_NEWLINE, .line = line });
                }
                if (lang == VEX_LANG_PY) at_line_start = true;
            }
            line++;
            i++;
            continue;
        }
        /* Line continuation backslash in Python/C/Shell */
        if (c == '\\' && i + 1 < len && (src[i + 1] == '\n' || (src[i + 1] == '\r' && i + 2 < len && src[i + 2] == '\n'))) {
            i += (src[i + 1] == '\r') ? 3 : 2;
            line++;
            continue;
        }

        /* Comments */
        if ((lang == VEX_LANG_PY || lang == VEX_LANG_RUBY || lang == VEX_LANG_SH) && c == '#') {
            while (i < len && src[i] != '\n') i++;
            continue;
        }
        if ((lang == VEX_LANG_C || lang == VEX_LANG_CPP || lang == VEX_LANG_VEX) && c == '#') {
            /* C preprocessor directive */
            size_t p = i + 1;
            while (p < len && (src[p] == ' ' || src[p] == '\t')) p++;
            if (p + 6 <= len && memcmp(src + p, "define", 6) == 0 && (p + 6 == len || isspace((unsigned char)src[p + 6]))) {
                p += 6;
                while (p < len && (src[p] == ' ' || src[p] == '\t')) p++;
                size_t ns = p;
                while (p < len && (isalnum((unsigned char)src[p]) || src[p] == '_')) p++;
                size_t nl = p - ns;
                while (p < len && (src[p] == ' ' || src[p] == '\t')) p++;
                size_t vs = p;
                while (p < len && src[p] != '\n' && !(src[p] == '/' && p + 1 < len && src[p + 1] == '/')) p++;
                if (nl > 0 && nl < 63 && nmacros < 64) {
                    char tmp[64];
                    size_t vl = p - vs;
                    if (vl > 0 && vl < 63) {
                        memcpy(tmp, src + vs, vl); tmp[vl] = '\0';
                        char *endp = NULL;
                        long long v = strtoll(tmp, &endp, 0);
                        if (endp != tmp) {
                            memcpy(macros[nmacros].name, src + ns, nl);
                            macros[nmacros].name[nl] = '\0';
                            macros[nmacros].val = (int64_t)v;
                            macros[nmacros].is_num = true;
                            nmacros++;
                        }
                    }
                }
            }
            while (i < len && src[i] != '\n') i++;
            continue;
        }
        if (lang != VEX_LANG_PY && lang != VEX_LANG_LUA && lang != VEX_LANG_RUBY && lang != VEX_LANG_SH && c == '/' && i + 1 < len && src[i + 1] == '/') {
            while (i < len && src[i] != '\n') i++;
            continue;
        }
        if (lang != VEX_LANG_PY && lang != VEX_LANG_LUA && lang != VEX_LANG_RUBY && lang != VEX_LANG_SH && c == '/' && i + 1 < len && src[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(src[i] == '*' && src[i + 1] == '/')) {
                if (src[i] == '\n') line++;
                i++;
            }
            if (i + 1 < len) i += 2;
            continue;
        }
        if (lang == VEX_LANG_LUA && c == '-' && i + 1 < len && src[i + 1] == '-') {
            if (i + 3 < len && src[i + 2] == '[' && src[i + 3] == '[') {
                i += 4;
                while (i + 1 < len && !(src[i] == ']' && src[i + 1] == ']')) {
                    if (src[i] == '\n') line++;
                    i++;
                }
                if (i + 1 < len) i += 2;
            } else {
                while (i < len && src[i] != '\n') i++;
            }
            continue;
        }

        /* Python f-string f"..." or f'...' */
        bool is_fstr = false;
        if ((c == 'f' || c == 'F') && i + 1 < len && (src[i + 1] == '"' || src[i + 1] == '\'')) {
            is_fstr = true;
            i++;
            c = src[i];
        }

        /* Strings */
        if (c == '"' || c == '\'' || c == '`') {
            char quote = c;
            bool triple = (i + 2 < len && src[i + 1] == quote && src[i + 2] == quote && quote != '`');
            i += triple ? 3 : 1;
            char *buf = (char *)vex_arena_alloc(a, len - i + 4, 1);
            uint32_t blen = 0;
            while (i < len) {
                if (triple) {
                    if (i + 2 < len && src[i] == quote && src[i + 1] == quote && src[i + 2] == quote) {
                        i += 3; break;
                    }
                } else {
                    if (src[i] == quote) { i++; break; }
                }
                if (src[i] == '\\' && i + 1 < len) {
                    i++;
                    char e = src[i++];
                    if (e == 'n') buf[blen++] = '\n';
                    else if (e == 't') buf[blen++] = '\t';
                    else if (e == 'r') buf[blen++] = '\r';
                    else if (e == '0') buf[blen++] = '\0';
                    else buf[blen++] = e;
                } else {
                    if (src[i] == '\n') line++;
                    buf[blen++] = src[i++];
                }
            }
            buf[blen] = '\0';
            push_tok(a, out, (VexTok){
                .kind = TOK_STR, .start = buf, .len = blen, .line = line,
                .is_fstring = is_fstr || (quote == '`')
            });
            continue;
        }

        /* Numbers */
        if (isdigit((unsigned char)c) || (c == '.' && i + 1 < len && isdigit((unsigned char)src[i + 1]))) {
            size_t start = i;
            bool is_float = false;
            char numbuf[128];
            int np = 0;
            if (c == '0' && i + 1 < len && (src[i + 1] == 'x' || src[i + 1] == 'X' || src[i + 1] == 'b' || src[i + 1] == 'B')) {
                char basec = src[i + 1];
                i += 2;
                int base = (basec == 'x' || basec == 'X') ? 16 : 2;
                uint64_t uv = 0;
                while (i < len && (src[i] == '_' || (base == 16 ? isxdigit((unsigned char)src[i]) : (src[i] == '0' || src[i] == '1')))) {
                    if (src[i] != '_') {
                        int d = isdigit((unsigned char)src[i]) ? (src[i] - '0') : (tolower((unsigned char)src[i]) - 'a' + 10);
                        uv = uv * (uint64_t)base + (uint64_t)d;
                    }
                    i++;
                }
                while (i < len && (src[i] == 'u' || src[i] == 'U' || src[i] == 'l' || src[i] == 'L')) i++;
                push_tok(a, out, (VexTok){ .kind = TOK_INT, .start = src + start, .len = (uint32_t)(i - start), .line = line, .ival = (int64_t)uv });
                continue;
            }
            while (i < len) {
                char nc = src[i];
                if (isdigit((unsigned char)nc)) {
                    if (np < 120) numbuf[np++] = nc;
                    i++;
                } else if (nc == '_') {
                    i++;
                } else if (nc == '.' && !(i + 1 < len && src[i + 1] == '.') && !is_float) {
                    is_float = true;
                    if (np < 120) numbuf[np++] = nc;
                    i++;
                } else if ((nc == 'e' || nc == 'E') && !memchr(numbuf, 'e', (size_t)np)) {
                    is_float = true;
                    if (np < 120) numbuf[np++] = nc;
                    i++;
                    if (i < len && (src[i] == '+' || src[i] == '-')) {
                        if (np < 120) numbuf[np++] = src[i];
                        i++;
                    }
                } else {
                    break;
                }
            }
            /* Strip C/Rust numeric suffixes: LL, ULL, i64, u64, f64, f */
            if (i < len && (src[i] == 'u' || src[i] == 'U' || src[i] == 'l' || src[i] == 'L' || src[i] == 'i' || src[i] == 'f')) {
                if (src[i] == 'f' && (i + 1 >= len || !isalpha((unsigned char)src[i + 1]))) is_float = true;
                while (i < len && isalnum((unsigned char)src[i])) i++;
            }
            numbuf[np] = '\0';
            if (is_float) {
                push_tok(a, out, (VexTok){ .kind = TOK_FLOAT, .start = src + start, .len = (uint32_t)(i - start), .line = line, .fval = strtod(numbuf, NULL) });
            } else {
                push_tok(a, out, (VexTok){ .kind = TOK_INT, .start = src + start, .len = (uint32_t)(i - start), .line = line, .ival = strtoll(numbuf, NULL, 10) });
            }
            continue;
        }

        /* Identifiers & Keywords (plus Zig @import / @builtin) */
        if (isalpha((unsigned char)c) || c == '_' || (c == '@' && i + 1 < len && isalpha((unsigned char)src[i + 1]))) {
            size_t start = i;
            if (c == '@') i++;
            while (i < len && (isalnum((unsigned char)src[i]) || src[i] == '_')) i++;
            uint32_t ilen = (uint32_t)(i - start);

            /* C #define constant substitution */
            bool macro_sub = false;
            if (lang == VEX_LANG_C || lang == VEX_LANG_CPP) {
                for (int m = 0; m < nmacros; m++) {
                    if (strlen(macros[m].name) == ilen && memcmp(macros[m].name, src + start, ilen) == 0) {
                        push_tok(a, out, (VexTok){ .kind = TOK_INT, .start = src + start, .len = ilen, .line = line, .ival = macros[m].val });
                        macro_sub = true;
                        break;
                    }
                }
            }
            if (macro_sub) continue;

            bool is_macro = false;
            if (i < len && src[i] == '!' && !(i + 1 < len && src[i + 1] == '=')) {
                is_macro = true;
                i++;
            }
            VexTokKind k = classify_ident(src + start, ilen, lang);
            push_tok(a, out, (VexTok){ .kind = k, .start = src + start, .len = ilen, .line = line, .is_macro = is_macro });
            continue;
        }

        /* Multi-char operators & punctuation */
        size_t rem = len - i;
        if (rem >= 3) {
            if (memcmp(src + i, "===", 3) == 0) { push_tok(a, out, (VexTok){ .kind = TOK_EQ, .line = line }); i += 3; continue; }
            if (memcmp(src + i, "!==", 3) == 0) { push_tok(a, out, (VexTok){ .kind = TOK_NE, .line = line }); i += 3; continue; }
            if (memcmp(src + i, "//=", 3) == 0) { push_tok(a, out, (VexTok){ .kind = TOK_DSLASHEQ, .line = line }); i += 3; continue; }
            if (memcmp(src + i, "<<=", 3) == 0) { push_tok(a, out, (VexTok){ .kind = TOK_SHLEQ, .line = line }); i += 3; continue; }
            if (memcmp(src + i, ">>=", 3) == 0) { push_tok(a, out, (VexTok){ .kind = TOK_SHREQ, .line = line }); i += 3; continue; }
            if (memcmp(src + i, "..=", 3) == 0) { push_tok(a, out, (VexTok){ .kind = TOK_DOTDOTEQ, .line = line }); i += 3; continue; }
        }
        if (rem >= 2) {
            const char *p = src + i;
            if (p[0] == '*' && p[1] == '*') { push_tok(a, out, (VexTok){ .kind = TOK_DSTAR, .line = line }); i += 2; continue; }
            if (p[0] == '/' && p[1] == '/') { push_tok(a, out, (VexTok){ .kind = TOK_DSLASH, .line = line }); i += 2; continue; }
            if (p[0] == '+' && p[1] == '+') { push_tok(a, out, (VexTok){ .kind = TOK_PLUSPLUS, .line = line }); i += 2; continue; }
            if (p[0] == '-' && p[1] == '-') { push_tok(a, out, (VexTok){ .kind = TOK_MINUSMINUS, .line = line }); i += 2; continue; }
            if (p[0] == '+' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_PLUSEQ, .line = line }); i += 2; continue; }
            if (p[0] == '-' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_MINUSEQ, .line = line }); i += 2; continue; }
            if (p[0] == '*' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_STAREQ, .line = line }); i += 2; continue; }
            if (p[0] == '/' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_SLASHEQ, .line = line }); i += 2; continue; }
            if (p[0] == '%' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_PERCENTEQ, .line = line }); i += 2; continue; }
            if (p[0] == '&' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_AMPEQ, .line = line }); i += 2; continue; }
            if (p[0] == '|' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_PIPEEQ, .line = line }); i += 2; continue; }
            if (p[0] == '^' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_CARETEQ, .line = line }); i += 2; continue; }
            if (p[0] == '=' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_EQ, .line = line }); i += 2; continue; }
            if ((p[0] == '!' || p[0] == '~') && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_NE, .line = line }); i += 2; continue; }
            if (p[0] == '<' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_LE, .line = line }); i += 2; continue; }
            if (p[0] == '>' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_GE, .line = line }); i += 2; continue; }
            if (p[0] == '&' && p[1] == '&') { push_tok(a, out, (VexTok){ .kind = TOK_ANDAND, .line = line }); i += 2; continue; }
            if (p[0] == '|' && p[1] == '|') { push_tok(a, out, (VexTok){ .kind = TOK_OROR, .line = line }); i += 2; continue; }
            if (p[0] == '<' && p[1] == '<') { push_tok(a, out, (VexTok){ .kind = TOK_SHL, .line = line }); i += 2; continue; }
            if (p[0] == '>' && p[1] == '>') { push_tok(a, out, (VexTok){ .kind = TOK_SHR, .line = line }); i += 2; continue; }
            if (p[0] == '-' && p[1] == '>') { push_tok(a, out, (VexTok){ .kind = TOK_ARROW, .line = line }); i += 2; continue; }
            if (p[0] == '=' && p[1] == '>') { push_tok(a, out, (VexTok){ .kind = TOK_FATARROW, .line = line }); i += 2; continue; }
            if (p[0] == '.' && p[1] == '.') { push_tok(a, out, (VexTok){ .kind = (lang == VEX_LANG_LUA ? TOK_CONCAT : TOK_DOTDOT), .line = line }); i += 2; continue; }
            if (p[0] == ':' && p[1] == ':') { push_tok(a, out, (VexTok){ .kind = TOK_COLONCOLON, .line = line }); i += 2; continue; }
            if (p[0] == ':' && p[1] == '=') { push_tok(a, out, (VexTok){ .kind = TOK_COLONEQ, .line = line }); i += 2; continue; }
        }

        /* Shell $VAR / $((expr)) / ${VAR} */
        if (lang == VEX_LANG_SH && c == '$') {
            if (i + 2 < len && src[i + 1] == '(' && src[i + 2] == '(') {
                push_tok(a, out, (VexTok){ .kind = TOK_LPAREN, .line = line });
                i += 3;
                continue;
            }
            i++;
            if (i < len && src[i] == '{') i++;
            size_t vs = i;
            while (i < len && (isalnum((unsigned char)src[i]) || src[i] == '_')) i++;
            push_tok(a, out, (VexTok){ .kind = TOK_IDENT, .start = src + vs, .len = (uint32_t)(i - vs), .line = line });
            if (i < len && src[i] == '}') i++;
            continue;
        }
        if (lang == VEX_LANG_SH && c == ')' && i + 1 < len && src[i + 1] == ')') {
            push_tok(a, out, (VexTok){ .kind = TOK_RPAREN, .line = line });
            i += 2;
            continue;
        }

        /* Single char */
        VexTokKind sk = TOK_EOF;
        switch (c) {
            case '(': sk = TOK_LPAREN; bracket_depth++; break;
            case ')': sk = TOK_RPAREN; if (bracket_depth > 0) bracket_depth--; break;
            case '[': sk = TOK_LBRACK; bracket_depth++; break;
            case ']': sk = TOK_RBRACK; if (bracket_depth > 0) bracket_depth--; break;
            case '{': sk = TOK_LBRACE; bracket_depth++; break;
            case '}': sk = TOK_RBRACE; if (bracket_depth > 0) bracket_depth--; break;
            case ',': sk = TOK_COMMA; break;
            case '.': sk = TOK_DOT; break;
            case ':': sk = TOK_COLON; break;
            case ';': sk = TOK_SEMI; break;
            case '?': sk = TOK_QUESTION; break;
            case '#': sk = TOK_HASH; break;
            case '+': sk = TOK_PLUS; break;
            case '-': sk = TOK_MINUS; break;
            case '*': sk = TOK_STAR; break;
            case '/': sk = TOK_SLASH; break;
            case '%': sk = TOK_PERCENT; break;
            case '=': sk = TOK_ASSIGN; break;
            case '<': sk = TOK_LT; break;
            case '>': sk = TOK_GT; break;
            case '!': sk = TOK_BANG; break;
            case '&': sk = TOK_AMP; break;
            case '|': sk = TOK_PIPE; break;
            case '^': sk = TOK_CARET; break;
            case '~': sk = TOK_TILDE; break;
            default:
                snprintf(err_buf, err_cap, "line %u: unexpected character '%c'", line, c);
                return false;
        }
        push_tok(a, out, (VexTok){ .kind = sk, .start = src + i, .len = 1, .line = line });
        i++;
    }

    if (lang == VEX_LANG_PY) {
        if (out->count > 0 && out->tokens[out->count - 1].kind != TOK_NEWLINE &&
            out->tokens[out->count - 1].kind != TOK_DEDENT) {
            push_tok(a, out, (VexTok){ .kind = TOK_NEWLINE, .line = line });
        }
        while (indent_top > 0) {
            indent_top--;
            push_tok(a, out, (VexTok){ .kind = TOK_DEDENT, .line = line });
        }
    }
    push_tok(a, out, (VexTok){ .kind = TOK_EOF, .line = line });
    return true;
}
