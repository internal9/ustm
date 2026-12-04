/* NOTES:
 * - line & column? handling
 * - fix 'ungetc' as 1st arg requires int
 * - read all of file into memory then byte by byte faster than byte per disk read?
 * - chunking necessary for embedded only?
 * - fixed-size 32-bit instrs => byc constant table for strings & etc w/ large bytes # => 
 * - ungetc returning pushe dback charatcer insted of preceding character, fix lastc()
 * - fix line & column stuff
 */

#include "ustm.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <stdint.h>
#include <limits.h>
#include <stdbool.h>

// NOTE: Assumption, despite ambiguity
#define TAB_WIDTH_GUESS 8
// NOTE: applies to kws & user-defined idents (var, func name, etc)
#define MAX_ID_LEN 64
// #define MAX_STR_LEN 512
// NOTE: Static hashing, 'MAX_IDS' should be a *power of 2* since using bitwise modulo
// TBD: Might need const table (including string) in byc => string interning too? ORRR 'pushstr' 'movestr'
#define MAX_IDS 512

#define upd_pos_fw_(c) ( ((c) == '\n') ? (line++, column = 1) : (last_column = column++) )
#define upd_pos_bw_(c) ( ((c) == '\n') ? (line--, column = last_column) : (last_column = column++) )
#define nextc() (upd_pos_fw_(lazy_cur_c = getc(src_fp)), lazy_cur_c)
#define peekc() (ungetc(getc(src_fp), src_fp))
// TODO: fix
#define lastc() (upd_pos_bw_(ungetc(lazy_cur_c, src_fp)))

#define lex_err_fmt(fmt, ...) err_fmt("[%d,%d]: " fmt, line, column, __VA_ARGS__)
#define lex_err(msg)          err_fmt("[%d,%d]: " msg, line, column)

static FILE* src_fp;  // SET BY: 'lex_init()'

/* USED BY: 'ustemgen.c' */
int tk;
int tk_line = 0, tk_column = 0; // NOTE: start line & column of a tk
char tk_val_txt[MAX_STR_LEN];  // TBD: copy char (& process escape seqs) per fgetc?
int txt_n = 0;
ustm_int tk_val_int;  // NOTE: Holds character values too
ustm_num tk_val_num;

static int line = 1, column = 0;
static int last_column;
static int lazy_cur_c;

// NOTE: 'lex_init()' will make it equal 'TK_UD_ID_FIRST' anyways
static int tk_id = TK_KW_FIRST;

// TBD: change 'id' -> 'sym'
static struct Id {
  char name[MAX_ID_LEN];
  int len;
  int tk;
} ids[MAX_IDS] = {0};

// NOTE: In same order as enums
static const char* kws[] = {
  "const", "ref",
  "null", "true", "false",
  "bool", "char", "int", "num",
  "array", "struct",
  "if", "elif", "else",
  "while", "for",
  "cases", "jmp",
  "fn",
};

// TODO: handling signed ints & nums when unary '-' expr
/* only base10 values have fraction feature */
static void
lex_int(bool is_hex)
{
  tk_val_int = 0;
  int c;
  if (is_hex) {
    for (int i = 0; i < 8; i++) {
      switch (c = nextc()) {
      case 'a': case 'A': tk_val_int <<= 4 | 10; break;
      case 'b': case 'B': tk_val_int <<= 4 | 11; break;
      case 'c': case 'C': tk_val_int <<= 4 | 12; break;
      case 'd': case 'D': tk_val_int <<= 4 | 13; break;
      case 'e': case 'E': tk_val_int <<= 4 | 14; break;
      case 'f': case 'F': tk_val_int <<= 4 | 15; break;
      case '0': case '1': case '2': case '3': case '4':
      case '5': case '6': case '7': case '8': case '9':
        tk_val_int <<= 4 | (c - '0');
      default:
        return;
      }
    }
    if (isxdigit(peekc())) lex_err("Hexadecimal int exceeds max size");
  } else {
    // binary
    for (int i = 0; i < 64; i++) {
      switch (c = nextc()) {
      case '0': case '1':
        tk_val_int <<= 1 | (c - '0');
        break;
      case '2': case '3': case '4': case '5':
      case '6': case '7': case '8': case '9':
        err("Invalid binary digit");
        return;
      default:
        lastc();
        return;
      }
    }
    if (isdigit(peekc())) lex_err("Binary int exceeds max size");
  }
}

/*
  IF 'non-fractional_int' is true (1000% sure there is no *decimal point*,
  resulting from attempting to lex an int that would've *overflowed*)

  CHECK for *suffix* 'f', otherwise error, assuming an attempt at lexing a massive 'int'
*/

// TODO: check this
static void
lex_num(void)
{
  // IF success 'src_txt' is advanced beyond the lexed num
  errno = 0;

  bool has_decimal = false, has_suffix = false;
  char buf[64];
  for (int i = 0, c; c = nextc(), i < 64; i++) {
    if (c == '.') {
      if (has_decimal) {err("Duplicate decimal '.'"); return;}
      has_decimal = true;
    }
    else if (c == 'f' || c == 'F') {
      has_suffix = true;
      break;
    }
    if (!isdigit(c)) {lastc(); break;}
    buf[i] = c;
  }

  tk_val_num = strtod(buf, NULL);
  // assume a very large 'int' was attempted to be lexed
  if (!has_suffix && !has_decimal) {err("64-bit integer literal overflow"); return;}
  if (errno == ERANGE) {err("floating-point number overflow"); return;}
}

// NOTE: too lazy to error handle fget & set pos
static int
lex_dec_int_or_num(void)
{
  tk_val_int = 0;
  fpos_t start;
  fgetpos(src_fp, &start);
  for (int c; (c = nextc());) {
    if (c == '.' || c == 'f') break;
    if (!isdigit(c)) {lastc(); return TK_LIT_INT;}
    if (tk_val_int > INT64_MAX / 10) break;
    // C standard guarantees decimal digits are in order
    tk_val_int *= 10;
    if (tk_val_int > INT64_MAX - (c - '0')) break;
    tk_val_int += (c - '0');
  }

  // to allow rereading previous digit(s)
  fsetpos(src_fp, &start);
  lex_num();
  return TK_LIT_NUM;
}

// FNV Constants for 32-Bit
#define HASH_BASIS (uint32_t) 0x811c9dc5
#define HASH_PRIME (uint32_t) 0x01000193
//NOTE: 'c' -> 'unsigned char' to remove possible zero-extension if direct conversion to 'uint32_t'
#define FNV1A(hash, c) ((hash ^ (unsigned char) (c)) * HASH_PRIME)

#define IS_ID_C(c) (isalnum((c)) || (c) ==  '_')

// TBD
static int
id_put_or_find(uint32_t hash)
{
  //for (int i = 0; i < txt_n; i++) putc(tk_val_txt[i], stdout);
  //putchar('\n');
  // kw ids accounted for in check too lazy to do otherwise
  if (tk_id - TK_KW_FIRST == MAX_IDS) err("Max identiifers count reached");
  hash &= (MAX_IDS - 1);
  for (int i = 0; i < MAX_IDS; i++) {
    struct Id* p_id = ids + ( (hash + i) & (MAX_IDS - 1) );
    //printf("%d %d\n", id.len, txt_n);
    
    if (p_id->len == txt_n && !memcmp(tk_val_txt, p_id->name, txt_n)) return p_id->tk;
    if (p_id->len == 0) {
      memcpy(p_id->name, tk_val_txt, txt_n);
      p_id->len = txt_n;
      p_id->tk = tk_id++;
      return p_id->tk;
    }
  }
  
}

// TBD: 'tk_val_txt' replaced by txt buffers containing all txt & js use ptrs
static int
lex_id(void)
{
  // TODO: max_sym & str checks
  txt_n = 0;
  uint32_t hash = HASH_BASIS;
  for (int c; c = nextc(), IS_ID_C(c); hash = FNV1A(hash, c), tk_val_txt[txt_n++] = c);
  lastc();
  return id_put_or_find(hash);
}

static inline char
esc_seq(int c2)
{
  switch(c2) {
  case '0':  return '\0';
  case 'n':  return '\n';
  case 't':  return '\t';
  case '\\': return '\\';
  case '\'': return '\'';
  case '"':  return '"';
  default:   err("Invalid escape sequence"); return -1;
  }
}

// used to lex a lit char & used by lit str cuz lazy
static bool
lex_char(bool is_tk_lit_str)
{
  int c = nextc();
  printf("%d\n", c);
  switch (c) {
  case EOF:  lex_err("Char got EOF");
  case '\'': lex_err("Char cannot be empty");
  case '\\': c = esc_seq(nextc()); break;
  case '"': if (is_tk_lit_str) return true;  // don't write '"' to buf
  case '_': case '\t': break;
  default:
    if (!isalnum(c) && !ispunct(c) && c != ' ' && c != '_') lex_err("Char must be ASCII idk");
  }
  if (is_tk_lit_str) tk_val_txt[txt_n++] = c;
  else {
    if (nextc() != '\'') lex_err("Expected closing '\\'");
    tk_val_int = c;
  }
  return false;
}

static void
lex_str(void)
{
  for (;;) {
    if (txt_n > MAX_STR_LEN) {err("String size exceeded limit"); return;}
    if (lex_char(true)) return;
  }
}

static void
skip_comment(bool is_multi_line)
{
  int c;
  if (is_multi_line) {
    int line_start = line, column_start = column - 1;
    while (1) {
      if ((c = nextc()) == EOF)   goto multi_line_err;
    else if (c == '*') {
        if ((c = nextc()) == EOF) goto multi_line_err;
        if (c == '/') return;
      }
    }
    multi_line_err:
      lex_err_fmt("Unterminated block comment defined at [%d,%d]", line_start, column_start);
  }
  else
    do if ((c = nextc()) == EOF) {lastc(); break;} while (c != '\n');
}

static const int c_cases2[] = {
  ['!'] = TK_NEQ,
  ['='] = TK_EQ,
  ['/'] = TK_DIV_AS,
  ['*'] = TK_MUL_AS,
  ['%'] = TK_MOD_AS
};

static const int c_cases3[] = {
  ['+'] = (TK_INC << 4) | TK_ADD_AS,
  ['-'] = (TK_DEC << 4) | TK_SUB_AS,
  ['&'] = (TK_L_AND << 4) | TK_AND_AS,
  ['|'] = (TK_L_OR << 4) | TK_OR_AS,
};

static const int c2_cases4[] = {
  ['^'] = (TK_XOR << 8) | (TK_XOR_AS << 4) | (TK_POW_AS),
  ['<'] = (TK_SH_L << 8) | (TK_SH_L_AS << 4) | (TK_LEQ),
  ['>'] = (TK_SH_R << 8) | (TK_SH_R_AS << 4) | (TK_GEQ),
};

// NOTES: line & column are not recorded only at error
int
lex_next(void)
{
  int c, c2;
skip_non_tk:
  switch (c = nextc()) {
  case ' ': case '\t': case '\n':
      goto skip_non_tk;
  case '/':
      printf("c %c\n", c);
      c = nextc();
      if (c == '/' || c == '*') skip_comment(c == '*');
      else {lastc(); c = '/'; break;}
      goto skip_non_tk;
  }
  
  tk_line = line, tk_column = column;
  switch (c) {
  case EOF:
    if (ferror(src_fp)) err("Lexing source read error");
    tk = EOF;
    break;
  case '/': case '!': case '=': case '*': case '%':
    tk = ( (nextc() == '=') ? (c_cases2[c]) : (lastc(), c) );
    break;
  case '+': case '-': case '&': case '|':
    if ((c2 = nextc()) == c) tk = c_cases3[c] & 0xF0;
    else tk = (c2 == '=') ? (c_cases3[c] & 0x0F) : (lastc(), c);
    break;
  case '<': case '>': case '^': {
    c2 = nextc();
    if (c2 == '=') tk = c2_cases4[c] & 0x00F;
    else if (c2 == c) {tk = (nextc() == '=') ? (c2_cases4[c] & 0x0F0) : (lastc(), c2_cases4[c] & 0xF00);}
    else {lastc(); tk = c;}
    break;
  }
  case '.':
    if (isdigit(peekc())) {lastc(); lex_num(); tk = TK_LIT_NUM; break;}
  case ',': case '[': case ']': case '{': case '}':
  case '(': case ')': case '?': case ':': case ';':
    tk = c;
    break;
  case '\'': lex_char(false); tk = TK_LIT_CHAR; break;
  case '"':  lex_str();       tk = TK_LIT_STR; break;
  case '0':
    switch (c = nextc()) {
    case 'b': case 'B':
    case 'x': case 'X':
     lex_int(c == 'x' || c == 'X');
     tk = TK_LIT_INT;
     break;
    default: lastc();
    }
  case '1': case '2': case '3': case '4': case '5':
  case '6': case '7': case '8': case '9':
    lastc();
    tk = lex_dec_int_or_num(); break;
  case '_': lastc(); tk = lex_id(); break;
  default:
    if (isalpha(c)) {lastc(); tk = lex_id(); break;}
    if (isprint(c)) lex_err_fmt("Invalid symbol '%c', character code of %d", c, c);
    else lex_err_fmt("Invalid non-printable symbol, character code of %d", c);
  }
  return tk;
}

void
lex_init(FILE* src_fp_arg)
{
  for (int i = 0; i < sizeof(kws) / sizeof(*kws); i++) {
    uint32_t hash = HASH_BASIS;
    const char* kw = kws[i];
    for (int c; IS_ID_C(c = kw[txt_n]); hash = FNV1A(hash, c), tk_val_txt[txt_n++] = c);
    id_put_or_find(hash);
    txt_n = 0;
  }
  
  src_fp = src_fp_arg;
  lex_next(); // first tk
}

// void

