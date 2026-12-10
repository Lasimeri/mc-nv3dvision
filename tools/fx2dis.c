/*
 * fx2dis.c - recursive-descent disassembler for Cypress EZ-USB FX2 (8051 core)
 * RAM firmware in the vendor record format used by native/nv3d_mc.c
 * (upload_firmware): repeated [len:2 BE][addr:2 BE][len bytes].
 *
 * Purpose: read the emitter firmware's own machine code (timer 2, endpoint
 * buffers, phase lock) instead of trusting third-party notes.
 *
 * Method:
 *   1. Load every record into a 64 KiB image with a "loaded" bitmap; records
 *      at 0xE600 of length 1 (CPUCS) are listed but not mapped into code.
 *   2. Table-driven decode of all 256 opcodes: each entry holds the length
 *      and an operand template; the template's operand count is re-derived at
 *      start-up and must equal the stated length, and the 256 lengths must sum
 *      to OPLEN_TOTAL (395 for the 8051 set encoded here, 0xA5 counted as a
 *      1-byte reserved opcode).
 *   3. Code discovery from 0x0000 and every interrupt vector (0x0003..0x002B
 *      step 8, FX2 0x0033..0x006B step 8), following LJMP/AJMP/SJMP, the
 *      conditional branches and LCALL/ACALL; it stops at RET/RETI, at
 *      unconditional jumps and at JMP @A+DPTR (reported as unresolved). FX2
 *      autovector tables (vector 0x43/0x53 -> LJMP table of 4-byte
 *      "LJMP x; NOP" entries) are followed entry by entry and reported.
 *   4. Labels L_xxxx (jump targets) and sub_xxxx (call targets), a caller
 *      cross-reference per subroutine, unreached loaded bytes as db lines.
 *   5. Self-checks: loaded byte count == sum of RAM record lengths, every
 *      decoded instruction lies in loaded memory, no instruction overlap.
 *
 * Usage: fx2dis FIRMWARE [START END]    (START/END hex or decimal, inclusive
 *        START, exclusive END; that range is also listed linearly)
 * Build: tcc -Wall -Werror -o build/tools/fx2dis tools/fx2dis.c
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define OPLEN_TOTAL 395

/* operand template letters inside {}: i imm8, I imm16, d direct, b bit,
 * n /bit, r rel8, a addr11, L addr16, s direct (source of MOV d,d: first byte) */
struct op { uint8_t len; const char *fmt; };

static const struct op ops[256] = {
/*00*/	{1,"NOP"},{2,"AJMP {a}"},{3,"LJMP {L}"},{1,"RR A"},{1,"INC A"},{2,"INC {d}"},{1,"INC @R0"},{1,"INC @R1"},
	{1,"INC R0"},{1,"INC R1"},{1,"INC R2"},{1,"INC R3"},{1,"INC R4"},{1,"INC R5"},{1,"INC R6"},{1,"INC R7"},
/*10*/	{3,"JBC {b},{r}"},{2,"ACALL {a}"},{3,"LCALL {L}"},{1,"RRC A"},{1,"DEC A"},{2,"DEC {d}"},{1,"DEC @R0"},{1,"DEC @R1"},
	{1,"DEC R0"},{1,"DEC R1"},{1,"DEC R2"},{1,"DEC R3"},{1,"DEC R4"},{1,"DEC R5"},{1,"DEC R6"},{1,"DEC R7"},
/*20*/	{3,"JB {b},{r}"},{2,"AJMP {a}"},{1,"RET"},{1,"RL A"},{2,"ADD A,{i}"},{2,"ADD A,{d}"},{1,"ADD A,@R0"},{1,"ADD A,@R1"},
	{1,"ADD A,R0"},{1,"ADD A,R1"},{1,"ADD A,R2"},{1,"ADD A,R3"},{1,"ADD A,R4"},{1,"ADD A,R5"},{1,"ADD A,R6"},{1,"ADD A,R7"},
/*30*/	{3,"JNB {b},{r}"},{2,"ACALL {a}"},{1,"RETI"},{1,"RLC A"},{2,"ADDC A,{i}"},{2,"ADDC A,{d}"},{1,"ADDC A,@R0"},{1,"ADDC A,@R1"},
	{1,"ADDC A,R0"},{1,"ADDC A,R1"},{1,"ADDC A,R2"},{1,"ADDC A,R3"},{1,"ADDC A,R4"},{1,"ADDC A,R5"},{1,"ADDC A,R6"},{1,"ADDC A,R7"},
/*40*/	{2,"JC {r}"},{2,"AJMP {a}"},{2,"ORL {d},A"},{3,"ORL {d},{i}"},{2,"ORL A,{i}"},{2,"ORL A,{d}"},{1,"ORL A,@R0"},{1,"ORL A,@R1"},
	{1,"ORL A,R0"},{1,"ORL A,R1"},{1,"ORL A,R2"},{1,"ORL A,R3"},{1,"ORL A,R4"},{1,"ORL A,R5"},{1,"ORL A,R6"},{1,"ORL A,R7"},
/*50*/	{2,"JNC {r}"},{2,"ACALL {a}"},{2,"ANL {d},A"},{3,"ANL {d},{i}"},{2,"ANL A,{i}"},{2,"ANL A,{d}"},{1,"ANL A,@R0"},{1,"ANL A,@R1"},
	{1,"ANL A,R0"},{1,"ANL A,R1"},{1,"ANL A,R2"},{1,"ANL A,R3"},{1,"ANL A,R4"},{1,"ANL A,R5"},{1,"ANL A,R6"},{1,"ANL A,R7"},
/*60*/	{2,"JZ {r}"},{2,"AJMP {a}"},{2,"XRL {d},A"},{3,"XRL {d},{i}"},{2,"XRL A,{i}"},{2,"XRL A,{d}"},{1,"XRL A,@R0"},{1,"XRL A,@R1"},
	{1,"XRL A,R0"},{1,"XRL A,R1"},{1,"XRL A,R2"},{1,"XRL A,R3"},{1,"XRL A,R4"},{1,"XRL A,R5"},{1,"XRL A,R6"},{1,"XRL A,R7"},
/*70*/	{2,"JNZ {r}"},{2,"ACALL {a}"},{2,"ORL C,{b}"},{1,"JMP @A+DPTR"},{2,"MOV A,{i}"},{3,"MOV {d},{i}"},{2,"MOV @R0,{i}"},{2,"MOV @R1,{i}"},
	{2,"MOV R0,{i}"},{2,"MOV R1,{i}"},{2,"MOV R2,{i}"},{2,"MOV R3,{i}"},{2,"MOV R4,{i}"},{2,"MOV R5,{i}"},{2,"MOV R6,{i}"},{2,"MOV R7,{i}"},
/*80*/	{2,"SJMP {r}"},{2,"AJMP {a}"},{2,"ANL C,{b}"},{1,"MOVC A,@A+PC"},{1,"DIV AB"},{3,"MOV {s},{d}"},{2,"MOV {d},@R0"},{2,"MOV {d},@R1"},
	{2,"MOV {d},R0"},{2,"MOV {d},R1"},{2,"MOV {d},R2"},{2,"MOV {d},R3"},{2,"MOV {d},R4"},{2,"MOV {d},R5"},{2,"MOV {d},R6"},{2,"MOV {d},R7"},
/*90*/	{3,"MOV DPTR,{I}"},{2,"ACALL {a}"},{2,"MOV {b},C"},{1,"MOVC A,@A+DPTR"},{2,"SUBB A,{i}"},{2,"SUBB A,{d}"},{1,"SUBB A,@R0"},{1,"SUBB A,@R1"},
	{1,"SUBB A,R0"},{1,"SUBB A,R1"},{1,"SUBB A,R2"},{1,"SUBB A,R3"},{1,"SUBB A,R4"},{1,"SUBB A,R5"},{1,"SUBB A,R6"},{1,"SUBB A,R7"},
/*A0*/	{2,"ORL C,{n}"},{2,"AJMP {a}"},{2,"MOV C,{b}"},{1,"INC DPTR"},{1,"MUL AB"},{1,"?A5 (reserved)"},{2,"MOV @R0,{d}"},{2,"MOV @R1,{d}"},
	{2,"MOV R0,{d}"},{2,"MOV R1,{d}"},{2,"MOV R2,{d}"},{2,"MOV R3,{d}"},{2,"MOV R4,{d}"},{2,"MOV R5,{d}"},{2,"MOV R6,{d}"},{2,"MOV R7,{d}"},
/*B0*/	{2,"ANL C,{n}"},{2,"ACALL {a}"},{2,"CPL {b}"},{1,"CPL C"},{3,"CJNE A,{i},{r}"},{3,"CJNE A,{d},{r}"},{3,"CJNE @R0,{i},{r}"},{3,"CJNE @R1,{i},{r}"},
	{3,"CJNE R0,{i},{r}"},{3,"CJNE R1,{i},{r}"},{3,"CJNE R2,{i},{r}"},{3,"CJNE R3,{i},{r}"},{3,"CJNE R4,{i},{r}"},{3,"CJNE R5,{i},{r}"},{3,"CJNE R6,{i},{r}"},{3,"CJNE R7,{i},{r}"},
/*C0*/	{2,"PUSH {d}"},{2,"AJMP {a}"},{2,"CLR {b}"},{1,"CLR C"},{1,"SWAP A"},{2,"XCH A,{d}"},{1,"XCH A,@R0"},{1,"XCH A,@R1"},
	{1,"XCH A,R0"},{1,"XCH A,R1"},{1,"XCH A,R2"},{1,"XCH A,R3"},{1,"XCH A,R4"},{1,"XCH A,R5"},{1,"XCH A,R6"},{1,"XCH A,R7"},
/*D0*/	{2,"POP {d}"},{2,"ACALL {a}"},{2,"SETB {b}"},{1,"SETB C"},{1,"DA A"},{3,"DJNZ {d},{r}"},{1,"XCHD A,@R0"},{1,"XCHD A,@R1"},
	{2,"DJNZ R0,{r}"},{2,"DJNZ R1,{r}"},{2,"DJNZ R2,{r}"},{2,"DJNZ R3,{r}"},{2,"DJNZ R4,{r}"},{2,"DJNZ R5,{r}"},{2,"DJNZ R6,{r}"},{2,"DJNZ R7,{r}"},
/*E0*/	{1,"MOVX A,@DPTR"},{2,"AJMP {a}"},{1,"MOVX A,@R0"},{1,"MOVX A,@R1"},{1,"CLR A"},{2,"MOV A,{d}"},{1,"MOV A,@R0"},{1,"MOV A,@R1"},
	{1,"MOV A,R0"},{1,"MOV A,R1"},{1,"MOV A,R2"},{1,"MOV A,R3"},{1,"MOV A,R4"},{1,"MOV A,R5"},{1,"MOV A,R6"},{1,"MOV A,R7"},
/*F0*/	{1,"MOVX @DPTR,A"},{2,"ACALL {a}"},{1,"MOVX @R0,A"},{1,"MOVX @R1,A"},{1,"CPL A"},{2,"MOV {d},A"},{1,"MOV @R0,A"},{1,"MOV @R1,A"},
	{1,"MOV R0,A"},{1,"MOV R1,A"},{1,"MOV R2,A"},{1,"MOV R3,A"},{1,"MOV R4,A"},{1,"MOV R5,A"},{1,"MOV R6,A"},{1,"MOV R7,A"},
};

/* SFR names, 8051/8052 plus FX2 (FX2 TRM / fx2regs.h). Unknown -> raw. */
static const char *sfr[128];
static void init_sfr(void)
{
	static const struct { uint8_t a; const char *n; } t[] = {
		{0x80,"IOA"},{0x81,"SP"},{0x82,"DPL"},{0x83,"DPH"},{0x84,"DPL1"},{0x85,"DPH1"},
		{0x86,"DPS"},{0x87,"PCON"},{0x88,"TCON"},{0x89,"TMOD"},{0x8A,"TL0"},{0x8B,"TL1"},
		{0x8C,"TH0"},{0x8D,"TH1"},{0x8E,"CKCON"},{0x90,"IOB"},{0x91,"EXIF"},{0x92,"MPAGE"},
		{0x98,"SCON0"},{0x99,"SBUF0"},{0x9A,"AUTOPTRH1"},{0x9B,"AUTOPTRL1"},{0x9D,"AUTOPTRH2"},
		{0x9E,"AUTOPTRL2"},{0xA0,"IOC"},{0xA1,"INT2CLR"},{0xA2,"INT4CLR"},{0xA8,"IE"},
		{0xAA,"EP2468STAT"},{0xAB,"EP24FIFOFLGS"},{0xAC,"EP68FIFOFLGS"},{0xAF,"AUTOPTRSETUP"},
		{0xB0,"IOD"},{0xB1,"IOE"},{0xB2,"OEA"},{0xB3,"OEB"},{0xB4,"OEC"},{0xB5,"OED"},{0xB6,"OEE"},
		{0xB8,"IP"},{0xBA,"EP01STAT"},{0xBB,"GPIFTRIG"},{0xC0,"SCON1"},{0xC1,"SBUF1"},
		{0xC8,"T2CON"},{0xCA,"RCAP2L"},{0xCB,"RCAP2H"},{0xCC,"TL2"},{0xCD,"TH2"},{0xD0,"PSW"},
		{0xD8,"EICON"},{0xE0,"ACC"},{0xE8,"EIE"},{0xF0,"B"},{0xF8,"EIP"},
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) sfr[t[i].a - 0x80] = t[i].n;
}

/* bit names for bit-addressable SFRs: 8 names per base, NULL -> SFR.n */
static const struct { uint8_t base; const char *n[8]; } bitn[] = {
	{0x88,{"IT0","IE0","IT1","IE1","TR0","TF0","TR1","TF1"}},
	{0x98,{"RI","TI","RB8","TB8","REN","SM2","SM1","SM0"}},
	{0xA8,{"EX0","ET0","EX1","ET1","ES0","ET2","ES1","EA"}},
	{0xB8,{"PX0","PT0","PX1","PT1","PS0","PT2","PS1",NULL}},
	{0xC8,{"CP_RL2","C_T2","TR2","EXEN2","TCLK","RCLK","EXF2","TF2"}},
	{0xD0,{"P","F1","OV","RS0","RS1","F0","AC","CY"}},
	{0xD8,{NULL,NULL,NULL,"INT6","RESI","ERESI",NULL,"SMOD1"}},
	{0xE8,{"EUSB","EI2C","EIEX4","EIEX5","EIEX6",NULL,NULL,NULL}},
	{0xF8,{"PUSB","PI2C","PX4","PX5","PX6",NULL,NULL,NULL}},
};

/* XDATA register names (FX2 TRM) for MOV DPTR,#imm annotations */
static const struct { uint16_t a; const char *n; } xreg[] = {
	{0xE600,"CPUCS"},{0xE601,"IFCONFIG"},{0xE602,"PINFLAGSAB"},{0xE603,"PINFLAGSCD"},
	{0xE604,"FIFORESET"},{0xE605,"BREAKPT"},{0xE60B,"REVCTL"},{0xE610,"EP1OUTCFG"},
	{0xE611,"EP1INCFG"},{0xE612,"EP2CFG"},{0xE613,"EP4CFG"},{0xE614,"EP6CFG"},
	{0xE615,"EP8CFG"},{0xE618,"EP2FIFOCFG"},{0xE619,"EP4FIFOCFG"},{0xE61A,"EP6FIFOCFG"},
	{0xE61B,"EP8FIFOCFG"},{0xE648,"INPKTEND"},{0xE649,"OUTPKTEND"},{0xE650,"EP2FIFOIE"},
	{0xE658,"IBNIE"},{0xE659,"IBNIRQ"},{0xE65A,"NAKIE"},{0xE65B,"NAKIRQ"},{0xE65C,"USBIE"},
	{0xE65D,"USBIRQ"},{0xE65E,"EPIE"},{0xE65F,"EPIRQ"},{0xE660,"GPIFIE"},{0xE661,"GPIFIRQ"},
	{0xE662,"USBERRIE"},{0xE663,"USBERRIRQ"},{0xE665,"INT2IVEC"},{0xE666,"INT4IVEC"},
	{0xE668,"INTSETUP"},{0xE670,"PORTACFG"},{0xE671,"PORTCCFG"},{0xE672,"PORTECFG"},
	{0xE680,"USBCS"},{0xE681,"SUSPEND"},{0xE682,"WAKEUPCS"},{0xE683,"TOGCTL"},
	{0xE684,"USBFRAMEH"},{0xE685,"USBFRAMEL"},{0xE687,"FNADDR"},{0xE68A,"EP0BCH"},
	{0xE68B,"EP0BCL"},{0xE68D,"EP1OUTBC"},{0xE68F,"EP1INBC"},{0xE690,"EP2BCH"},
	{0xE691,"EP2BCL"},{0xE694,"EP4BCH"},{0xE695,"EP4BCL"},{0xE698,"EP6BCH"},{0xE699,"EP6BCL"},
	{0xE69C,"EP8BCH"},{0xE69D,"EP8BCL"},{0xE6A0,"EP0CS"},{0xE6A1,"EP1OUTCS"},
	{0xE6A2,"EP1INCS"},{0xE6A3,"EP2CS"},{0xE6A4,"EP4CS"},{0xE6A5,"EP6CS"},{0xE6A6,"EP8CS"},
	{0xE6B3,"SUDPTRH"},{0xE6B4,"SUDPTRL"},{0xE6B5,"SUDPTRCTL"},{0xE6B8,"SETUPDAT"},
	{0xE740,"EP0BUF"},{0xE780,"EP1OUTBUF"},{0xE7C0,"EP1INBUF"},{0xF000,"EP2FIFOBUF"},
	{0xF400,"EP4FIFOBUF"},{0xF800,"EP6FIFOBUF"},{0xFC00,"EP8FIFOBUF"},
};

static uint8_t mem[65536];
static uint8_t loaded[65536 / 8];
static uint8_t isstart[65536 / 8], iscode[65536 / 8], islab[65536 / 8], issub[65536 / 8];
#define BGET(m, a) (((m)[(a) >> 3] >> ((a) & 7)) & 1)
#define BSET(m, a) ((m)[(a) >> 3] |= (uint8_t)(1u << ((a) & 7)))

/* call xref: flat list of (target, caller) */
static uint16_t xr_t[8192], xr_c[8192];
static int nxr;
static uint16_t unres[1024];
static int nunres;
static uint16_t work[65536];
static int nwork;
static int bad_unloaded, bad_overlap;

static int is_loaded(unsigned a) { return a < 65536 && BGET(loaded, a); }

static void sfrname(char *o, size_t n, unsigned d)
{
	if (d >= 0x80 && sfr[d - 0x80]) snprintf(o, n, "%s", sfr[d - 0x80]);
	else snprintf(o, n, "0x%02X", d);
}

static void bitname(char *o, size_t n, unsigned b)
{
	if (b < 0x80) { snprintf(o, n, "0x%02X.%u", 0x20 + (b >> 3), b & 7); return; }
	unsigned base = b & 0xF8, bit = b & 7;
	for (size_t i = 0; i < sizeof bitn / sizeof bitn[0]; i++)
		if (bitn[i].base == base && bitn[i].n[bit]) { snprintf(o, n, "%s", bitn[i].n[bit]); return; }
	char s[24];
	sfrname(s, sizeof s, base);
	snprintf(o, n, "%s.%u", s, bit);
}

static const char *xname(unsigned a)
{
	for (size_t i = 0; i < sizeof xreg / sizeof xreg[0]; i++) if (xreg[i].a == a) return xreg[i].n;
	return NULL;
}

/* derive operand byte count from a template */
static int tmpl_bytes(const char *f)
{
	int n = 0;
	for (; *f; f++) {
		if (*f != '{') continue;
		char c = f[1];
		n += (c == 'I' || c == 'L') ? 2 : 1;
	}
	return n;
}

/* branch target of instruction at pc, or -1. kind: 1 jump, 2 call */
static int target(unsigned pc, int *kind)
{
	uint8_t op = mem[pc];
	const struct op *e = &ops[op];
	*kind = 0;
	if ((op & 0x1F) == 0x01) {
		*kind = (op & 0x10) ? 2 : 1;
		return (int)((((pc + 2) & 0xF800) | ((unsigned)(op >> 5) << 8) | mem[(pc + 1) & 0xFFFF]) & 0xFFFF);
	}
	if (op == 0x02 || op == 0x12) {
		*kind = op == 0x12 ? 2 : 1;
		return (mem[(pc + 1) & 0xFFFF] << 8) | mem[(pc + 2) & 0xFFFF];
	}
	if (strstr(e->fmt, "{r}")) {
		*kind = 1;
		return (int)((pc + e->len + (int8_t)mem[(pc + e->len - 1) & 0xFFFF]) & 0xFFFF);
	}
	return -1;
}

/* 0 continue, 1 stop (ret/uncond), 2 stop unresolved */
static int flow_stop(uint8_t op)
{
	if (op == 0x22 || op == 0x32 || op == 0x02 || op == 0x80 || (op & 0x1F) == 0x01) return 1;
	if (op == 0x73) return 2;
	return 0;
}

static void push(unsigned a) { if (nwork < 65536) work[nwork++] = (uint16_t)a; }

static void discover(void)
{
	while (nwork) {
		unsigned pc = work[--nwork];
		for (;;) {
			if (BGET(isstart, pc)) break;
			if (BGET(iscode, pc)) { bad_overlap++; printf("; CHECK overlap: entry 0x%04X inside another instruction\n", pc); break; }
			if (!is_loaded(pc)) { bad_unloaded++; printf("; CHECK flow reaches unloaded 0x%04X\n", pc); break; }
			uint8_t op = mem[pc];
			unsigned len = ops[op].len;
			int ok = 1;
			for (unsigned k = 0; k < len; k++) {
				if (!is_loaded(pc + k)) ok = 0;
				if (k && BGET(iscode, (pc + k) & 0xFFFF)) ok = 0;
			}
			if (!ok) { bad_unloaded++; printf("; CHECK instruction at 0x%04X spans unloaded or decoded bytes\n", pc); break; }
			BSET(isstart, pc);
			for (unsigned k = 0; k < len; k++) BSET(iscode, (pc + k) & 0xFFFF);
			int kind, t = target(pc, &kind);
			if (t >= 0) {
				BSET(islab, (unsigned)t);
				if (kind == 2) {
					BSET(issub, (unsigned)t);
					if (nxr < 8192) { xr_t[nxr] = (uint16_t)t; xr_c[nxr] = (uint16_t)pc; nxr++; }
				}
				push((unsigned)t);
			}
			int s = flow_stop(op);
			if (s == 2 && nunres < 1024) unres[nunres++] = (uint16_t)pc;
			if (s) break;
			pc = (pc + len) & 0xFFFF;
		}
	}
}

static void label_of(char *o, size_t n, unsigned a)
{
	if (BGET(issub, a)) snprintf(o, n, "sub_%04X", a);
	else if (BGET(islab, a)) snprintf(o, n, "L_%04X", a);
	else snprintf(o, n, "0x%04X", a);
}

static void format_insn(char *out, size_t n, unsigned pc)
{
	uint8_t op = mem[pc];
	const char *f = ops[op].fmt;
	unsigned bi = 1;
	size_t o = 0;
	char tmp[48];
	char cmt[64] = "";
	/* MOV d,d (0x85): encoding src,dst; template {s} = dst printed first */
	unsigned b1 = mem[(pc + 1) & 0xFFFF], b2 = mem[(pc + 2) & 0xFFFF];
	for (; *f && o + 1 < n; f++) {
		if (*f != '{') { out[o++] = *f; continue; }
		char c = f[1];
		f += 2;
		unsigned v = mem[(pc + bi) & 0xFFFF];
		switch (c) {
		case 'i': snprintf(tmp, sizeof tmp, "#0x%02X", v); bi++; break;
		case 'I': {
			unsigned w = (v << 8) | mem[(pc + bi + 1) & 0xFFFF];
			snprintf(tmp, sizeof tmp, "#0x%04X", w);
			const char *xn = xname(w);
			if (xn) snprintf(cmt, sizeof cmt, "  ; %s", xn);
			bi += 2;
			break; }
		case 'd':
			if (op == 0x85) { sfrname(tmp, sizeof tmp, b1); }
			else { sfrname(tmp, sizeof tmp, v); bi++; }
			break;
		case 's': sfrname(tmp, sizeof tmp, b2); bi = 3; break;
		case 'b': bitname(tmp, sizeof tmp, v); bi++; break;
		case 'n': tmp[0] = '/'; bitname(tmp + 1, sizeof tmp - 1, v); bi++; break;
		case 'r': case 'a': case 'L': {
			int k, t = target(pc, &k);
			label_of(tmp, sizeof tmp, (unsigned)t);
			break; }
		default: snprintf(tmp, sizeof tmp, "?"); break;
		}
		for (char *p = tmp; *p && o + 1 < n; p++) out[o++] = *p;
	}
	out[o] = 0;
	if (cmt[0] && o + strlen(cmt) + 1 < n) strcat(out, cmt);
}

static void print_insn(unsigned pc)
{
	char lab[24], txt[128], raw[16] = "";
	unsigned len = ops[mem[pc]].len;
	if (BGET(islab, pc)) { label_of(lab, sizeof lab, pc); printf("%s:\n", lab); }
	for (unsigned k = 0; k < len; k++) snprintf(raw + 3 * k, sizeof raw - 3 * k, "%02X ", mem[(pc + k) & 0xFFFF]);
	format_insn(txt, sizeof txt, pc);
	int kind, t = target(pc, &kind);
	printf("  %04X  %-9s  %s", pc, raw, txt);
	if (t >= 0) printf("    ; -> %04X", (unsigned)t);
	if (mem[pc] == 0x73) printf("    ; UNRESOLVED computed jump");
	printf("\n");
}

static unsigned parse_num(const char *s) { return (unsigned)strtoul(s, NULL, 0); }

int main(int argc, char **argv)
{
	if (argc != 2 && argc != 4) { fprintf(stderr, "usage: %s FIRMWARE [START END]\n", argv[0]); return 2; }
	/* table self-check */
	unsigned total = 0;
	for (int i = 0; i < 256; i++) {
		total += ops[i].len;
		if (tmpl_bytes(ops[i].fmt) + 1 != ops[i].len) {
			fprintf(stderr, "table error: opcode %02X length %u template %d\n", i, ops[i].len, tmpl_bytes(ops[i].fmt) + 1);
			return 3;
		}
	}
	if (total != OPLEN_TOTAL) { fprintf(stderr, "table error: lengths sum %u != %d\n", total, OPLEN_TOTAL); return 3; }
	init_sfr();

	FILE *f = fopen(argv[1], "rb");
	if (!f) { perror(argv[1]); return 1; }
	static uint8_t raw[65536 + 16];
	size_t sz = fread(raw, 1, sizeof raw, f);
	fclose(f);
	printf("; fx2dis: %s, %zu bytes\n; opcode table: 256 entries, length sum %u (expected %d), templates consistent\n",
		argv[1], sz, total, OPLEN_TOTAL);
	printf("; record table\n;  #   address  length  note\n");
	size_t off = 0;
	unsigned nrec = 0, sumram = 0;
	while (off < sz) {
		if (sz - off < 4) { printf("; CHECK trailing %zu bytes not a record\n", sz - off); return 1; }
		unsigned len = (raw[off] << 8) | raw[off + 1], addr = (raw[off + 2] << 8) | raw[off + 3];
		off += 4;
		if (len == 0 || len > sz - off) { printf("; CHECK bad record length %u at file offset %zu\n", len, off - 4); return 1; }
		if (addr == 0xE600 && len == 1) {
			printf("; %3u  0x%04X  %6u  CPUCS <- 0x%02X (%s)\n", nrec, addr, len, raw[off], raw[off] & 1 ? "hold reset" : "release");
		} else {
			if (addr + len > 0x4000) printf("; CHECK record above RAM 0x%04X+%u\n", addr, len);
			for (unsigned k = 0; k < len; k++) {
				if (BGET(loaded, addr + k)) printf("; CHECK byte 0x%04X loaded twice\n", addr + k);
				mem[addr + k] = raw[off + k];
				BSET(loaded, addr + k);
			}
			sumram += len;
			printf("; %3u  0x%04X  %6u  0x%04X..0x%04X\n", nrec, addr, len, addr, addr + len - 1);
		}
		off += len;
		nrec++;
	}
	unsigned nload = 0;
	for (unsigned a = 0; a < 65536; a++) nload += BGET(loaded, a);
	printf("; self-check: loaded bytes %u, sum of RAM record lengths %u: %s\n", nload, sumram, nload == sumram ? "OK" : "MISMATCH");

	/* entry points */
	push(0x0000);
	for (unsigned v = 0x03; v <= 0x6B; v += 8) if (is_loaded(v)) { push(v); BSET(islab, v); }
	discover();
	/* FX2 autovector tables behind INT2 (0x43) and INT4 (0x53) */
	for (unsigned v = 0x43; v <= 0x53; v += 0x10) {
		if (!is_loaded(v) || mem[v] != 0x02) continue;
		unsigned base = (mem[v + 1] << 8) | mem[v + 2], n = 0;
		for (unsigned e = base; e < base + 0x100 && is_loaded(e) && mem[e] == 0x02; e += 4, n++) {
			unsigned t = (mem[e + 1] << 8) | mem[e + 2];
			if (!BGET(isstart, e)) { push(e); BSET(islab, e); }
			BSET(islab, t);
			push(t);
		}
		printf("; autovector table behind 0x%02X at 0x%04X: %u LJMP entries followed\n", v, base, n);
		discover();
	}
	unsigned ncode = 0, ninsn = 0;
	for (unsigned a = 0; a < 65536; a++) { ncode += BGET(iscode, a); ninsn += BGET(isstart, a); }
	printf("; self-check: %u instructions, %u code bytes, %u unloaded/overlapping-span errors, %u entry-overlap errors\n",
		ninsn, ncode, bad_unloaded, bad_overlap);
	printf("; unresolved JMP @A+DPTR: %d", nunres);
	for (int i = 0; i < nunres; i++) printf(" %04X", unres[i]);
	printf("\n\n; ---- listing (recursive descent; db = never reached) ----\n");

	for (unsigned a = 0; a < 65536;) {
		if (!is_loaded(a)) { a++; continue; }
		if (BGET(isstart, a)) { print_insn(a); a += ops[mem[a]].len; continue; }
		unsigned s = a, k = 0;
		printf("  %04X  db", s);
		while (a < 65536 && is_loaded(a) && !BGET(isstart, a) && !BGET(iscode, a) && k < 16) {
			printf(" %02X", mem[a]);
			a++; k++;
		}
		if (k == 0) { printf(" ; CHECK orphan code byte %02X\n", mem[a]); a++; continue; }
		printf("\n");
	}

	printf("\n; ---- subroutine callers ----\n");
	for (unsigned t = 0; t < 65536; t++) {
		if (!BGET(issub, t)) continue;
		printf("sub_%04X:", t);
		for (int i = 0; i < nxr; i++) if (xr_t[i] == t) printf(" %04X", xr_c[i]);
		printf("\n");
	}

	if (argc == 4) {
		unsigned s = parse_num(argv[2]), e = parse_num(argv[3]);
		printf("\n; ---- linear 0x%04X..0x%04X ----\n", s, e);
		for (unsigned a = s; a < e && a < 65536;) {
			unsigned len = ops[mem[a]].len;
			int ok = 1;
			for (unsigned k = 0; k < len; k++) if (!is_loaded(a + k)) ok = 0;
			if (!ok) { printf("  %04X  (unloaded)\n", a); a++; continue; }
			print_insn(a);
			a += len;
		}
	}
	return (nload == sumram && !bad_unloaded && !bad_overlap) ? 0 : 1;
}
