// lass64_subfuncs.c
// x86_64 assembler (minimal) with .text/.data, .symtab, .rela.text
// Refactored into many small subfunctions and a single Context struct.

#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <ctype.h>
#include <errno.h>
#include <assert.h>

/* ---------------- ELF types ---------------- */

typedef uint16_t Elf64_Half;
typedef uint32_t Elf64_Word;
typedef int32_t Elf64_Sword;
typedef uint64_t Elf64_Xword;
typedef int64_t Elf64_Sxword;
typedef uint64_t Elf64_Addr;
typedef uint64_t Elf64_Off;
typedef uint8_t Elf_Byte;

#define EI_NIDENT 16

typedef struct {
	unsigned char e_ident[EI_NIDENT];
	Elf64_Half e_type;
	Elf64_Half e_machine;
	Elf64_Word e_version;
	Elf64_Addr e_entry;
	Elf64_Off e_phoff;
	Elf64_Off e_shoff;
	Elf64_Word e_flags;
	Elf64_Half e_ehsize;
	Elf64_Half e_phentsize;
	Elf64_Half e_phnum;
	Elf64_Half e_shentsize;
	Elf64_Half e_shnum;
	Elf64_Half e_shstrndx;
} Elf64_Ehdr;
typedef struct {
	Elf64_Word p_type;
	Elf64_Word p_flags;
	Elf64_Off p_offset;
	Elf64_Addr p_vaddr;
	Elf64_Addr p_paddr;
	Elf64_Xword p_filesz;
	Elf64_Xword p_memsz;
	Elf64_Xword p_align;
} Elf64_Phdr;
typedef struct {
	Elf64_Word sh_name;
	Elf64_Word sh_type;
	Elf64_Xword sh_flags;
	Elf64_Addr sh_addr;
	Elf64_Off sh_offset;
	Elf64_Xword sh_size;
	Elf64_Word sh_link;
	Elf64_Word sh_info;
	Elf64_Xword sh_addralign;
	Elf64_Xword sh_entsize;
} Elf64_Shdr;
typedef struct {
	Elf64_Word st_name;
	unsigned char st_info;
	unsigned char st_other;
	Elf64_Half st_shndx;
	Elf64_Addr st_value;
	Elf64_Xword st_size;
} Elf64_Sym;
typedef struct {
	Elf64_Addr r_offset;
	Elf64_Xword r_info;
	Elf64_Sxword r_addend;
} Elf64_Rela;

/* ---------------- Constants ---------------- */

typedef enum {
	SEC_UNDEF = 0, SEC_TEXT = 1, SEC_DATA = 2
} section_t;
typedef enum {
	R_X86_64_64 = 1, R_X86_64_PC32 = 2, R_X86_64_32S = 11
} reloc_type_t;

#define MAX_SYMBOLS 4096
#define MAX_RELOCS 8192

/* ---------------- Context and small types ---------------- */

typedef struct {
	char name[128];
	section_t section;
	uint64_t offset;
	int defined;
} sym_t;

typedef struct {
	char name[128];
	section_t section;
	uint64_t offset;
	reloc_type_t type;
	int64_t addend;
} reloc_t;

typedef struct {
	/* buffers */
	uint8_t *text_buf;
	size_t text_cap;
	uint64_t text_pos;
	uint8_t *data_buf;
	size_t data_cap;
	uint64_t data_pos;
	section_t current_section;

	/* symbols and relocs */
	sym_t symtab[MAX_SYMBOLS];
	int num_symbols;
	reloc_t relocs[MAX_RELOCS];
	int num_relocs;

	/* input */
	char *input_buf;
	size_t input_size;
} Context;

/* ---------------- Small helpers ---------------- */

static void* must_malloc(size_t n) {
	void *p = malloc(n);
	if (!p) {
		perror("malloc");
		exit(1);
	}
	return p;
}
static char* must_strdup(const char *s) {
	char *p = strdup(s);
	if (!p) {
		perror("strdup");
		exit(1);
	}
	return p;
}
static long long parse_int(const char *s) {
	if (!s)
		return 0;
	int sign = 1;
	const char *p = s;
	if (*p == '-') {
		sign = -1;
		p++;
	}
	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X'))
		return sign * strtoll(p + 2, NULL, 16);
	if (p[0] == 'x' || p[0] == 'X')
		return sign * strtoll(p + 1, NULL, 16);
	return sign * strtoll(p, NULL, 10);
}

/* ---------------- Buffer management (small functions) ---------------- */

static void ensure_buf(uint8_t **buf, size_t *cap, uint64_t need) {
	if (need <= *cap)
		return;
	size_t nc = (*cap == 0) ? 4096 : *cap * 2;
	while (need > nc)
		nc *= 2;
	*buf = realloc(*buf, nc);
	if (!*buf) {
		perror("realloc");
		exit(1);
	}
	memset(*buf + *cap, 0, nc - *cap);
	*cap = nc;
}

static void write_u8_section(Context *C, uint8_t v) {
	if (C->current_section == SEC_TEXT) {
		ensure_buf(&C->text_buf, &C->text_cap, C->text_pos + 1);
		C->text_buf[C->text_pos++] = v;
	} else {
		ensure_buf(&C->data_buf, &C->data_cap, C->data_pos + 1);
		C->data_buf[C->data_pos++] = v;
	}
}

static void write_u32_section(Context *C, uint32_t v) {
	write_u8_section(C, v & 0xFF);
	write_u8_section(C, (v >> 8) & 0xFF);
	write_u8_section(C, (v >> 16) & 0xFF);
	write_u8_section(C, (v >> 24) & 0xFF);
}

static void write_u64_section(Context *C, uint64_t v) {
	for (int i = 0; i < 8; ++i)
		write_u8_section(C, (v >> (8 * i)) & 0xFF);
}

/* ---------------- Register helpers ---------------- */

typedef struct {
	const char *name;
	int code;
} reg_t;
static reg_t regs[] = { { "rax", 0 }, { "rcx", 1 }, { "rdx", 2 }, { "rbx", 3 },
		{ "rsp", 4 }, { "rbp", 5 }, { "rsi", 6 }, { "rdi", 7 }, { "r8", 8 }, {
				"r9", 9 }, { "r10", 10 }, { "r11", 11 }, { "r12", 12 }, { "r13",
				13 }, { "r14", 14 }, { "r15", 15 }, { NULL, 0 } };

static int reg_code(const char *s) {
	for (int i = 0; regs[i].name; ++i)
		if (strcmp(regs[i].name, s) == 0)
			return regs[i].code;
	return -1;
}

#define MODRM(mod, reg, rm) (((mod&0x3)<<6) | ((reg&0x7)<<3) | (rm&0x7))
#define SIB(scale, index, base) (((scale&0x3)<<6) | ((index&0x7)<<3) | (base&0x7))

static void emit_rex_section(Context *C, int w, int r, int x, int b) {
	uint8_t rex = 0x40;
	if (w)
		rex |= 0x08;
	if (r)
		rex |= 0x04;
	if (x)
		rex |= 0x02;
	if (b)
		rex |= 0x01;
	if (rex != 0x40)
		write_u8_section(C, rex);
}

/* ---------------- Memory operand parsing ---------------- */

typedef struct {
	int mod;
	int rm;
	int sib_needed;
	uint8_t sib;
	int64_t disp;
	int base_reg;
	int index_reg;
	int scale;
} memop_t;

static memop_t memop_init(void) {
	memop_t m;
	memset(&m, 0, sizeof(m));
	m.base_reg = -1;
	m.index_reg = -1;
	m.scale = 1;
	return m;
}

static memop_t parse_mem(const char *s) {
	memop_t m = memop_init();
	const char *p = strchr(s, '[');
	if (!p)
		return m;
	p++;
	char buf[256];
	int bi = 0;
	while (*p && *p != ']' && bi < (int) sizeof(buf) - 1)
		buf[bi++] = *p++;
	buf[bi] = '\0';
	char *tok = strtok(buf, "+");
	while (tok) {
		while (*tok == ' ')
			tok++;
		char *mul = strchr(tok, '*');
		if (mul) {
			*mul = '\0';
			int rc = reg_code(tok);
			if (rc >= 0)
				m.index_reg = rc;
			m.scale = atoi(mul + 1);
			if (m.scale != 1 && m.scale != 2 && m.scale != 4 && m.scale != 8)
				m.scale = 1;
		} else {
			int rc = reg_code(tok);
			if (rc >= 0) {
				if (m.base_reg == -1)
					m.base_reg = rc;
				else if (m.index_reg == -1)
					m.index_reg = rc;
			} else {
				m.disp = parse_int(tok);
			}
		}
		tok = strtok(NULL, "+");
	}
	if (m.index_reg != -1 || (m.base_reg != -1 && m.base_reg >= 8))
		m.sib_needed = 1;
	if (m.disp == 0 && m.base_reg != 5)
		m.mod = 0;
	else if (m.disp >= -128 && m.disp <= 127)
		m.mod = 1;
	else
		m.mod = 2;
	if (m.sib_needed)
		m.rm = 4;
	else if (m.base_reg != -1)
		m.rm = m.base_reg & 0x7;
	else
		m.rm = 5;
	if (m.sib_needed) {
		int scale_bits = 0;
		if (m.scale == 1)
			scale_bits = 0;
		else if (m.scale == 2)
			scale_bits = 1;
		else if (m.scale == 4)
			scale_bits = 2;
		else if (m.scale == 8)
			scale_bits = 3;
		int index = (m.index_reg == -1) ? 4 : (m.index_reg & 0x7);
		int base = (m.base_reg == -1) ? 5 : (m.base_reg & 0x7);
		m.sib = SIB(scale_bits, index, base);
	}
	return m;
}

static void emit_modrm_sib_disp_section(Context *C, int mod, int reg,
		memop_t *m) {
	write_u8_section(C, MODRM(mod, reg & 0x7, m->rm & 0x7));
	if (m->sib_needed)
		write_u8_section(C, m->sib);
	if (mod == 1)
		write_u8_section(C, (uint8_t) m->disp);
	else if (mod == 2 || (m->rm == 5 && mod == 0))
		write_u32_section(C, (uint32_t) m->disp);
}

/* ---------------- Symbols and relocations ---------------- */

static int find_symbol_index(Context *C, const char *name) {
	for (int i = 0; i < C->num_symbols; ++i)
		if (strcmp(C->symtab[i].name, name) == 0)
			return i;
	return -1;
}

static void add_symbol_undef(Context *C, const char *name) {
	if (find_symbol_index(C, name) >= 0)
		return;
	if (C->num_symbols >= MAX_SYMBOLS)
		return;
	strncpy(C->symtab[C->num_symbols].name, name,
			sizeof(C->symtab[C->num_symbols].name) - 1);
	C->symtab[C->num_symbols].defined = 0;
	C->symtab[C->num_symbols].section = SEC_UNDEF;
	C->symtab[C->num_symbols].offset = 0;
	C->num_symbols++;
}

static void add_symbol_def(Context *C, const char *name, section_t sec,
		uint64_t offset) {
	int idx = find_symbol_index(C, name);
	if (idx >= 0) {
		C->symtab[idx].defined = 1;
		C->symtab[idx].section = sec;
		C->symtab[idx].offset = offset;
		return;
	}
	if (C->num_symbols >= MAX_SYMBOLS)
		return;
	strncpy(C->symtab[C->num_symbols].name, name,
			sizeof(C->symtab[C->num_symbols].name) - 1);
	C->symtab[C->num_symbols].defined = 1;
	C->symtab[C->num_symbols].section = sec;
	C->symtab[C->num_symbols].offset = offset;
	C->num_symbols++;
}

static void record_reloc(Context *C, const char *name, section_t sec,
		uint64_t offset, reloc_type_t type, int64_t addend) {
	if (C->num_relocs >= MAX_RELOCS)
		return;
	strncpy(C->relocs[C->num_relocs].name, name,
			sizeof(C->relocs[C->num_relocs].name) - 1);
	C->relocs[C->num_relocs].section = sec;
	C->relocs[C->num_relocs].offset = offset;
	C->relocs[C->num_relocs].type = type;
	C->relocs[C->num_relocs].addend = addend;
	C->num_relocs++;
	add_symbol_undef(C, name);
}

/* ---------------- Tokenization ---------------- */

static char** tokenize_line(const char *line, int *count) {
	char **tokens = malloc(16 * sizeof(char*));
	int idx = 0;
	const char *p = line;
	while (*p && isspace((unsigned char )*p))
		p++;
	while (*p && *p != ';') {
		const char *start = p;
		if (*p == '[') {
			p++;
			while (*p && *p != ']')
				p++;
			if (*p == ']')
				p++;
		} else {
			while (*p && *p != ',' && !isspace((unsigned char )*p) && *p != ';')
				p++;
		}
		int len = p - start;
		if (len > 0) {
			char *tok = strndup(start, len);
			int L = strlen(tok);
			while (L > 0 && tok[L - 1] == ',') {
				tok[L - 1] = '\0';
				L--;
			}
			tokens[idx++] = tok;
		}
		while (*p && (isspace((unsigned char)*p) || *p == ','))
			p++;
	}
	tokens[idx] = NULL;
	*count = idx;
	return tokens;
}

static void free_tokens(char **toks, int n) {
	for (int i = 0; i < n; ++i)
		free(toks[i]);
	free(toks);
}

/* ---------------- Instruction table (small) ---------------- */

static const uint8_t op_mov_r_r[] = { 0x89 };
static const uint8_t op_mov_r_r_rev[] = { 0x8B };
static const uint8_t op_mov_ri[] = { 0xB8 };
static const uint8_t op_add_r_r[] = { 0x01 };
static const uint8_t op_add_r_ri[] = { 0x81 };
static const uint8_t op_sub_r_r[] = { 0x29 };
static const uint8_t op_sub_r_ri[] = { 0x81 };
static const uint8_t op_push_r[] = { 0x50 };
static const uint8_t op_pop_r[] = { 0x58 };
static const uint8_t op_call_rel32[] = { 0xE8 };
static const uint8_t op_ret[] = { 0xC3 };
static const uint8_t op_jmp_rel32[] = { 0xE9 };
static const uint8_t op_cmp_r_r[] = { 0x39 };
static const uint8_t op_je_rel8[] = { 0x74 };
static const uint8_t op_je_rel32[] = { 0x0F, 0x84 };
static const uint8_t op_jne_rel8[] = { 0x75 };
static const uint8_t op_jne_rel32[] = { 0x0F, 0x85 };
static const uint8_t op_xor_r_r[] = { 0x31 };
static const uint8_t op_lea[] = { 0x8D };
static const uint8_t op_syscall[] = { 0x0F, 0x05 };

typedef struct {
	const char *name;
	const uint8_t *opbytes;
	int opbytes_len;
	const char *pattern;
	int opcode_ext;
} instr_t;
static instr_t itable[] = { { "mov", op_mov_r_r, sizeof(op_mov_r_r), "mr", 0 },
		{ "mov", op_mov_r_r_rev, sizeof(op_mov_r_r_rev), "rm", 0 }, { "mov",
				op_mov_ri, sizeof(op_mov_ri), "ri", 0 }, { "add", op_add_r_r,
				sizeof(op_add_r_r), "mr", 0 }, { "add", op_add_r_ri,
				sizeof(op_add_r_ri), "ri", 0 }, { "sub", op_sub_r_r,
				sizeof(op_sub_r_r), "mr", 0 }, { "sub", op_sub_r_ri,
				sizeof(op_sub_r_ri), "ri", 5 }, { "push", op_push_r,
				sizeof(op_push_r), "r", 0 }, { "pop", op_pop_r,
				sizeof(op_pop_r), "r", 0 }, { "call", op_call_rel32,
				sizeof(op_call_rel32), "i", 0 }, { "ret", op_ret,
				sizeof(op_ret), "none", 0 }, { "jmp", op_jmp_rel32,
				sizeof(op_jmp_rel32), "i", 0 }, { "cmp", op_cmp_r_r,
				sizeof(op_cmp_r_r), "mr", 0 }, { "je", op_je_rel8,
				sizeof(op_je_rel8), "i8", 0 }, { "je", op_je_rel32,
				sizeof(op_je_rel32), "i", 0 }, { "jne", op_jne_rel8,
				sizeof(op_jne_rel8), "i8", 0 }, { "jne", op_jne_rel32,
				sizeof(op_jne_rel32), "i", 0 }, { "xor", op_xor_r_r,
				sizeof(op_xor_r_r), "mr", 0 }, { "lea", op_lea, sizeof(op_lea),
				"mr", 0 }, { "syscall", op_syscall, sizeof(op_syscall), "none",
				0 }, { NULL, NULL, 0, NULL, 0 } };

static instr_t* find_instr(const char *name) {
	for (int i = 0; itable[i].name; ++i)
		if (strcmp(itable[i].name, name) == 0)
			return &itable[i];
	return NULL;
}

/* ---------------- Small emit helpers (each tiny) ---------------- */

static void write_opbytes(Context *C, const uint8_t *op, int n) {
	for (int i = 0; i < n; ++i)
		write_u8_section(C, op[i]);
}
static int is_label_token(const char *tok) {
	if (!tok)
		return 0;
	if (tok[0] == '[')
		return 0;
	if (reg_code(tok) >= 0)
		return 0;
	if (tok[0] == '-' || isdigit((unsigned char )tok[0]) || tok[0] == 'x'
			|| tok[0] == 'X')
		return 0;
	return 1;
}
static int token_is_imm(const char *tok) {
	if (!tok)
		return 0;
	return (tok[0] == '-' || isdigit((unsigned char )tok[0]) || tok[0] == 'x'
			|| tok[0] == 'X');
}

/* emit mov reg, imm or label */
static void emit_mov_reg_imm_or_label(Context *C, const char *reg,
		const char *src) {
	int rd = reg_code(reg);
	int rex_b = (rd >> 3) & 1;
	emit_rex_section(C, 1, 0, 0, rex_b);
	write_u8_section(C, 0xB8 + (rd & 0x7));
	if (token_is_imm(src)) {
		write_u64_section(C, (uint64_t) parse_int(src));
	} else {
		uint64_t pos =
				(C->current_section == SEC_TEXT) ? C->text_pos : C->data_pos;
		for (int i = 0; i < 8; ++i)
			write_u8_section(C, 0);
		record_reloc(C, src, C->current_section, pos, R_X86_64_64, 0);
	}
}

/* emit call/jmp with label */
static void emit_call_or_jmp_with_label(Context *C, const uint8_t *op,
		int op_len, const char *target) {
	write_opbytes(C, op, op_len);
	uint64_t pos = (C->current_section == SEC_TEXT) ? C->text_pos : C->data_pos;
	write_u32_section(C, 0);
	record_reloc(C, target, C->current_section, pos, R_X86_64_PC32, -4);
}

/* emit conditional long jump */
static void emit_cond_jump_long(Context *C, const char *mn, const char *target) {
	if (strcmp(mn, "je") == 0) {
		write_u8_section(C, 0x0F);
		write_u8_section(C, 0x84);
	} else {
		write_u8_section(C, 0x0F);
		write_u8_section(C, 0x85);
	}
	uint64_t pos = (C->current_section == SEC_TEXT) ? C->text_pos : C->data_pos;
	write_u32_section(C, 0);
	record_reloc(C, target, C->current_section, pos, R_X86_64_PC32, -4);
}

/* emit reg, imm (add/sub) with possible label relocation */
static void emit_reg_imm_with_possible_label(Context *C, const char *mn,
		const char *reg, const char *immtok) {
	int rd = reg_code(reg);
	int rex_b = (rd >> 3) & 1;
	emit_rex_section(C, 1, 0, 0, rex_b);
	write_u8_section(C, 0x81);
	int regfield =
			(strcmp(mn, "add") == 0) ? 0 : ((strcmp(mn, "sub") == 0) ? 5 : 0);
	write_u8_section(C, MODRM(3, regfield, rd & 0x7));
	uint64_t pos = (C->current_section == SEC_TEXT) ? C->text_pos : C->data_pos;
	write_u32_section(C, 0);
	if (is_label_token(immtok))
		record_reloc(C, immtok, C->current_section, pos, R_X86_64_32S, 0);
	else {
		uint32_t val = (uint32_t) parse_int(immtok);
		uint8_t *buf =
				(C->current_section == SEC_TEXT) ? C->text_buf : C->data_buf;
		buf[pos + 0] = val & 0xFF;
		buf[pos + 1] = (val >> 8) & 0xFF;
		buf[pos + 2] = (val >> 16) & 0xFF;
		buf[pos + 3] = (val >> 24) & 0xFF;
	}
}

/* ---------------- Instruction emission dispatcher (small) ---------------- */

static void emit_instruction(Context *C, char **tokens, int tcount) {
	if (tcount == 0)
		return;
	const char *mn = tokens[0];

	if (strcmp(mn, ".section") == 0 && tcount >= 2) {
		if (strcmp(tokens[1], ".text") == 0)
			C->current_section = SEC_TEXT;
		else if (strcmp(tokens[1], ".data") == 0)
			C->current_section = SEC_DATA;
		return;
	}

	if (strcmp(mn, "db") == 0 || strcmp(mn, "dw") == 0 || strcmp(mn, "dd") == 0
			|| strcmp(mn, "dq") == 0) {
		for (int i = 1; i < tcount; ++i) {
			long long v = parse_int(tokens[i]);
			if (strcmp(mn, "db") == 0)
				write_u8_section(C, (uint8_t) v);
			else if (strcmp(mn, "dw") == 0) {
				write_u8_section(C, v & 0xFF);
				write_u8_section(C, (v >> 8) & 0xFF);
			} else if (strcmp(mn, "dd") == 0)
				write_u32_section(C, (uint32_t) v);
			else
				write_u64_section(C, (uint64_t) v);
		}
		return;
	}

	instr_t *ins = find_instr(mn);
	if (!ins) {
		fprintf(stderr, "Unknown instruction: %s\n", mn);
		return;
	}

	if (tcount == 1) {
		write_opbytes(C, ins->opbytes, ins->opbytes_len);
		return;
	}

	const char *op1 = tokens[1];
	const char *op2 = (tcount > 2) ? tokens[2] : NULL;

	int op1_reg = (reg_code(op1) >= 0);
	int op2_reg = (op2 && reg_code(op2) >= 0);
	int op1_mem = (strchr(op1, '[') != NULL);
	int op2_mem = (op2 && strchr(op2, '[') != NULL);
	int op1_imm = (token_is_imm(op1));
	int op2_imm = (op2 && token_is_imm(op2));

	/* mov reg, imm/label */
	if (strcmp(mn, "mov") == 0 && op1_reg && (op2_imm || is_label_token(op2))) {
		emit_mov_reg_imm_or_label(C, op1, op2);
		return;
	}

	/* push/pop */
	if ((strcmp(mn, "push") == 0 || strcmp(mn, "pop") == 0) && op1_reg
			&& !op2) {
		int rd = reg_code(op1);
		int rex_b = (rd >> 3) & 1;
		if (rd >= 8)
			emit_rex_section(C, 0, 0, 0, rex_b);
		uint8_t base = (strcmp(mn, "push") == 0) ? 0x50 : 0x58;
		write_u8_section(C, base + (rd & 0x7));
		return;
	}

	/* call/jmp */
	if ((strcmp(mn, "call") == 0 || strcmp(mn, "jmp") == 0)
			&& (is_label_token(op1) || op1_imm)) {
		emit_call_or_jmp_with_label(C, ins->opbytes, ins->opbytes_len, op1);
		return;
	}

	/* conditional jumps */
	if ((strcmp(mn, "je") == 0 || strcmp(mn, "jne") == 0)
			&& (is_label_token(op1) || op1_imm)) {
		emit_cond_jump_long(C, mn, op1);
		return;
	}

	/* two-register */
	if (op1_reg && op2_reg) {
		int r1 = reg_code(op1), r2 = reg_code(op2);
		int rex_r = (r2 >> 3) & 1;
		int rex_b = (r1 >> 3) & 1;
		emit_rex_section(C, 1, rex_r, 0, rex_b);
		write_opbytes(C, ins->opbytes, ins->opbytes_len);
		write_u8_section(C, MODRM(3, r2 & 0x7, r1 & 0x7));
		return;
	}

	/* reg, mem or mem, reg */
	if (op1_reg && op2_mem) {
		int rd = reg_code(op1);
		memop_t m = parse_mem(op2);
		int rex_r = (rd >> 3) & 1;
		int rex_x = (m.index_reg >> 3) & 1;
		int rex_b = (m.base_reg >> 3) & 1;
		emit_rex_section(C, 1, rex_r, rex_x, rex_b);
		write_opbytes(C, ins->opbytes, ins->opbytes_len);
		emit_modrm_sib_disp_section(C, m.mod, rd, &m);
		return;
	}
	if (op1_mem && op2_reg) {
		int rs = reg_code(op2);
		memop_t m = parse_mem(op1);
		int rex_r = (rs >> 3) & 1;
		int rex_x = (m.index_reg >> 3) & 1;
		int rex_b = (m.base_reg >> 3) & 1;
		emit_rex_section(C, 1, rex_r, rex_x, rex_b);
		write_opbytes(C, ins->opbytes, ins->opbytes_len);
		emit_modrm_sib_disp_section(C, m.mod, rs, &m);
		return;
	}

	/* reg, imm (add/sub) */
	if (op1_reg && (op2_imm || is_label_token(op2))) {
		emit_reg_imm_with_possible_label(C, mn, op1, op2);
		return;
	}

	fprintf(stderr, "Unhandled operand combination for %s\n", mn);
}

/* ---------------- Parsing lines and passes ---------------- */

static void parse_line(Context *C, char *line, int pass_no) {
	while (*line && isspace((unsigned char )*line))
		line++;
	if (*line == '\0' || *line == ';')
		return;

	char *colon = strchr(line, ':');
	if (colon) {
		*colon = '\0';
		if (pass_no == 1) {
			uint64_t off =
					(C->current_section == SEC_TEXT) ?
							C->text_pos : C->data_pos;
			add_symbol_def(C, line, C->current_section, off);
		}
		char *rest = colon + 1;
		while (*rest && isspace((unsigned char )*rest))
			rest++;
		if (*rest == '\0')
			return;
		line = rest;
	}

	int tcount = 0;
	char **tokens = tokenize_line(line, &tcount);
	if (tcount == 0) {
		free(tokens);
		return;
	}

	if (strcmp(tokens[0], ".section") == 0 && tcount >= 2) {
		if (strcmp(tokens[1], ".text") == 0)
			C->current_section = SEC_TEXT;
		else if (strcmp(tokens[1], ".data") == 0)
			C->current_section = SEC_DATA;
		free_tokens(tokens, tcount);
		return;
	}

	if (pass_no == 2)
		emit_instruction(C, tokens, tcount);
	else {
		for (int i = 0; i < tcount; ++i) {
			char *tok = tokens[i];
			if (tok[0] == '[')
				continue;
			if (reg_code(tok) >= 0)
				continue;
			if (tok[0] == '-' || isdigit((unsigned char )tok[0])
					|| tok[0] == 'x' || tok[0] == 'X')
				continue;
			add_symbol_undef(C, tok);
		}
	}

	free_tokens(tokens, tcount);
}

static void pass_buffer(Context *C, int pass_no) {
	char *p = C->input_buf;
	char *line = p;
	while (*p) {
		if (*p == '\r')
			*p = '\n';
		if (*p == '\n') {
			*p = '\0';
			parse_line(C, line, pass_no);
			p++;
			line = p;
		} else
			p++;
	}
	if (*line)
		parse_line(C, line, pass_no);
}

/* ---------------- ELF building helpers (small) ---------------- */

static char* build_strtab(Context *C, size_t *out_size) {
	size_t size = 1;
	for (int i = 0; i < C->num_symbols; ++i)
		size += strlen(C->symtab[i].name) + 1;
	char *buf = must_malloc(size);
	memset(buf, 0, size);
	size_t pos = 1;
	for (int i = 0; i < C->num_symbols; ++i) {
		strcpy(&buf[pos], C->symtab[i].name);
		pos += strlen(C->symtab[i].name) + 1;
	}
	*out_size = size;
	return buf;
}

static char* build_shstrtab(size_t *out_size) {
	const char *names[] = { "", ".shstrtab", ".text", ".data", ".rela.text",
			".symtab", ".strtab", NULL };
	size_t size = 1;
	for (int i = 1; names[i]; ++i)
		size += strlen(names[i]) + 1;
	char *buf = must_malloc(size);
	memset(buf, 0, size);
	size_t pos = 1;
	for (int i = 1; names[i]; ++i) {
		strcpy(&buf[pos], names[i]);
		pos += strlen(names[i]) + 1;
	}
	*out_size = size;
	return buf;
}

static Elf64_Sym* build_sym_entries(Context *C, int *out_count) {
	int count = 1 + C->num_symbols;
	Elf64_Sym *arr = calloc(count, sizeof(Elf64_Sym));
	size_t cur = 1;
	for (int i = 0; i < C->num_symbols; ++i) {
		arr[1 + i].st_name = (Elf64_Word) cur;
		cur += strlen(C->symtab[i].name) + 1;
		arr[1 + i].st_info = 0x10;
		arr[1 + i].st_other = 0;
		arr[1 + i].st_shndx =
				(C->symtab[i].section == SEC_TEXT) ?
						2 : ((C->symtab[i].section == SEC_DATA) ? 3 : 0);
		arr[1 + i].st_value = C->symtab[i].offset;
		arr[1 + i].st_size = 0;
	}
	*out_count = count;
	return arr;
}

static Elf64_Rela* build_rela_text(Context *C, int *out_count) {
	int cnt = 0;
	for (int i = 0; i < C->num_relocs; ++i)
		if (C->relocs[i].section == SEC_TEXT)
			cnt++;
	if (cnt == 0) {
		*out_count = 0;
		return NULL;
	}
	Elf64_Rela *arr = calloc(cnt, sizeof(Elf64_Rela));
	int ri = 0;
	for (int i = 0; i < C->num_relocs; ++i) {
		if (C->relocs[i].section != SEC_TEXT)
			continue;
		int sidx = find_symbol_index(C, C->relocs[i].name);
		if (sidx < 0)
			sidx = 0;
		uint64_t sym_index = 1 + sidx;
		uint64_t r_info = (sym_index << 32) | (uint64_t) C->relocs[i].type;
		arr[ri].r_offset = C->relocs[i].offset;
		arr[ri].r_info = r_info;
		arr[ri].r_addend = C->relocs[i].addend;
		ri++;
	}
	*out_count = cnt;
	return arr;
}

/* ---------------- Final ELF writer (small steps) ---------------- */

static void write_file(const char *name, uint8_t *buf, size_t size) {
	FILE *f = fopen(name, "wb");
	if (!f) {
		perror("fopen");
		return;
	}
	if (fwrite(buf, 1, size, f) != size)
		perror("fwrite");
	fclose(f);
}

static void write_elf_and_symbols(Context *C, const char *outname) {
	size_t strtab_size;
	char *strtab_buf = build_strtab(C, &strtab_size);
	size_t shstr_size;
	char *shstr = build_shstrtab(&shstr_size);
	int sym_count;
	Elf64_Sym *sym_entries = build_sym_entries(C, &sym_count);
	int rela_text_count;
	Elf64_Rela *rela_text = build_rela_text(C, &rela_text_count);

	size_t ehdr_size = sizeof(Elf64_Ehdr), phdr_size = sizeof(Elf64_Phdr);
	size_t off_text = ehdr_size + phdr_size;
	size_t off_data = off_text + C->text_pos;
	size_t off_rela_text = off_data + C->data_pos;
	size_t off_symtab = off_rela_text + (rela_text_count * sizeof(Elf64_Rela));
	size_t off_strtab = off_symtab + (sym_count * sizeof(Elf64_Sym));
	size_t off_shstrtab = off_strtab + strtab_size;
	int shnum = 7;
	size_t shdr_offset = off_shstrtab + shstr_size;
	size_t total_size = shdr_offset + shnum * sizeof(Elf64_Shdr);

	uint8_t *filebuf = calloc(1, total_size);

	Elf64_Ehdr eh;
	memset(&eh, 0, sizeof(eh));
	eh.e_ident[0] = 0x7f;
	eh.e_ident[1] = 'E';
	eh.e_ident[2] = 'L';
	eh.e_ident[3] = 'F';
	eh.e_ident[4] = 2;
	eh.e_ident[5] = 1;
	eh.e_ident[6] = 1;
	eh.e_type = 2;
	eh.e_machine = 0x3E;
	eh.e_version = 1;
	eh.e_entry = 0;
	eh.e_phoff = ehdr_size;
	eh.e_shoff = shdr_offset;
	eh.e_ehsize = sizeof(Elf64_Ehdr);
	eh.e_phentsize = sizeof(Elf64_Phdr);
	eh.e_phnum = 1;
	eh.e_shentsize = sizeof(Elf64_Shdr);
	eh.e_shnum = shnum;
	eh.e_shstrndx = 1;
	memcpy(filebuf, &eh, sizeof(eh));

	Elf64_Phdr ph;
	memset(&ph, 0, sizeof(ph));
	ph.p_type = 1;
	ph.p_flags = 5;
	ph.p_offset = 0;
	ph.p_vaddr = 0x400000;
	ph.p_paddr = 0x400000;
	ph.p_filesz = total_size;
	ph.p_memsz = total_size;
	ph.p_align = 0x1000;
	memcpy(filebuf + ehdr_size, &ph, sizeof(ph));

	if (C->text_pos)
		memcpy(filebuf + off_text, C->text_buf, C->text_pos);
	if (C->data_pos)
		memcpy(filebuf + off_data, C->data_buf, C->data_pos);
	if (rela_text_count && rela_text)
		memcpy(filebuf + off_rela_text, rela_text,
				rela_text_count * sizeof(Elf64_Rela));
	memcpy(filebuf + off_symtab, sym_entries, sym_count * sizeof(Elf64_Sym));
	memcpy(filebuf + off_strtab, strtab_buf, strtab_size);
	memcpy(filebuf + off_shstrtab, shstr, shstr_size);

	Elf64_Shdr *shdrs = (Elf64_Shdr*) (filebuf + shdr_offset);
	memset(shdrs, 0, shnum * sizeof(Elf64_Shdr));
	shdrs[1].sh_name = 1;
	shdrs[1].sh_type = 3;
	shdrs[1].sh_offset = off_shstrtab;
	shdrs[1].sh_size = shstr_size;
	shdrs[1].sh_addralign = 1;
	shdrs[2].sh_name = 1 + strlen(".shstrtab") + 1;
	shdrs[2].sh_type = 1;
	shdrs[2].sh_flags = 6;
	shdrs[2].sh_addr = 0x400000 + off_text;
	shdrs[2].sh_offset = off_text;
	shdrs[2].sh_size = C->text_pos;
	shdrs[2].sh_addralign = 16;
	shdrs[3].sh_name = shdrs[2].sh_name + strlen(".text") + 1;
	shdrs[3].sh_type = 1;
	shdrs[3].sh_flags = 3;
	shdrs[3].sh_addr = 0x400000 + off_data;
	shdrs[3].sh_offset = off_data;
	shdrs[3].sh_size = C->data_pos;
	shdrs[3].sh_addralign = 8;
	shdrs[4].sh_name = shdrs[3].sh_name + strlen(".data") + 1;
	shdrs[4].sh_type = 4;
	shdrs[4].sh_offset = off_rela_text;
	shdrs[4].sh_size = rela_text_count * sizeof(Elf64_Rela);
	shdrs[4].sh_link = 5;
	shdrs[4].sh_info = 2;
	shdrs[4].sh_addralign = 8;
	shdrs[4].sh_entsize = sizeof(Elf64_Rela);
	shdrs[5].sh_name = shdrs[4].sh_name + strlen(".rela.text") + 1;
	shdrs[5].sh_type = 2;
	shdrs[5].sh_offset = off_symtab;
	shdrs[5].sh_size = sym_count * sizeof(Elf64_Sym);
	shdrs[5].sh_link = 6;
	shdrs[5].sh_info = 1;
	shdrs[5].sh_addralign = 8;
	shdrs[5].sh_entsize = sizeof(Elf64_Sym);
	shdrs[6].sh_name = shdrs[5].sh_name + strlen(".symtab") + 1;
	shdrs[6].sh_type = 3;
	shdrs[6].sh_offset = off_strtab;
	shdrs[6].sh_size = strtab_size;
	shdrs[6].sh_addralign = 1;

	int main_idx = find_symbol_index(C, "main");
	if (main_idx >= 0 && C->symtab[main_idx].defined
			&& C->symtab[main_idx].section == SEC_TEXT) {
		eh.e_entry = 0x400000 + off_text + C->symtab[main_idx].offset;
		memcpy(filebuf, &eh, sizeof(eh));
	}

	write_file(outname, filebuf, total_size);

	FILE *sf = fopen("symbols.txt", "w");
	if (sf) {
		for (int i = 0; i < C->num_symbols; ++i) {
			uint64_t file_off =
					(C->symtab[i].section == SEC_TEXT) ?
							off_text + C->symtab[i].offset :
							off_data + C->symtab[i].offset;
			uint64_t vaddr = 0x400000 + file_off;
			fprintf(sf, "%-32s %6s 0x%016llx\n", C->symtab[i].name,
					(C->symtab[i].section == SEC_TEXT) ? ".text" : ".data",
					(unsigned long long) vaddr);
		}
		fclose(sf);
	}

	free(filebuf);
	free(sym_entries);
	free(strtab_buf);
	free(shstr);
	if (rela_text)
		free(rela_text);
}

/* ---------------- IO helpers ---------------- */

static char* read_file_to_buffer(const char *fname, size_t *out_size) {
	int fd = open(fname, O_RDONLY);
	if (fd < 0) {
		perror("open");
		return NULL;
	}
	off_t sz = lseek(fd, 0, SEEK_END);
	if (sz <= 0) {
		close(fd);
		return NULL;
	}
	lseek(fd, 0, SEEK_SET);
	char *buf = must_malloc(sz + 1);
	if (read(fd, buf, sz) != sz) {
		perror("read");
		close(fd);
		free(buf);
		return NULL;
	}
	buf[sz] = '\0';
	close(fd);
	*out_size = sz;
	return buf;
}

/* ---------------- Main ---------------- */

int main(int argc, char **argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: lass64_subfuncs input.s\n");
		return 1;
	}
	Context C;
	memset(&C, 0, sizeof(C));
	C.current_section = SEC_TEXT;

	C.input_buf = read_file_to_buffer(argv[1], &C.input_size);
	if (!C.input_buf)
		return 1;

	/* pass 1: collect labels and undefined references */
	pass_buffer(&C, 1);

	/* pass 2: emit code/data and record relocations */
	C.current_section = SEC_TEXT;
	C.text_pos = 0;
	C.data_pos = 0;
	pass_buffer(&C, 2);

	/* write ELF and symbol table */
	write_elf_and_symbols(&C, "output");

	free(C.input_buf);
	free(C.text_buf);
	free(C.data_buf);
	return 0;
}
