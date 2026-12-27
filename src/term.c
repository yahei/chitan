#include <sys/ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "term.h"
#include "util.h"
#include "colors.h"

/*
 * Term
 *
 * 疑似端末とバッファを管理する
 */

#define LINE(a, b)      ((a)->lines[(b) % (a)->maxlines])
#define IS_GC(c)        (BETWEEN((c), 0x20, 0x7f) || (c) & 0x80)

static void setDefaultPalette(Color *);
static void removeCharFromReadbuf(Term *, const char *);
static const char *changeMode(Term *, const char *, const enum receive_mode);
static const char *readNormal(Term *, const char *, const char *);
static const char *readCtlSeq(Term *, const char *, const char *);
static const char *GCs(Term *, const char *);
static const char *CC(Term *, const char *, const char *);
static const char *ESC(Term *, const char *, const char *);
static const char *CSI(Term *, const char *, const char *);
static const char *ESC_k(Term *, const char *, const char *);
static const char *OSC(Term *, const char *, const char *);
static void interpretOSC(Term *, char *);
static void linefeed(Term *);
static void setCursorPos(Term *, int, int);
static void moveCursorPos(Term *, int, int, int);
static void areaScroll(Term *, int, int, int);
static void initMode(Term *);
static void setMode(Term *, unsigned int, bool);
static void setDECMode(Term *, unsigned int, bool);
static void setScrBufSize(Term *term, int, int);
static void setSGR(Term *, char *, size_t);
static void setSGRColor(Color *, char **, const char *);
static const char *designateCharSet(Term *, const char *, const char *);

static const char *RCV[] = {
	[RCV_DCS] = "DCS",
	[RCV_SOS] = "SOS",
	[RCV_OSC] = "OSC",
	[RCV_PM]  = "PM",
	[RCV_APC] = "APC",
};

Term *
openTerm(int row, int col, int bufsize, const char *program, char *const cmd[])
{
	Term *term;
	char *sname;
	int slave;
	int i;

	/* 構造体の初期化 */
	term = xmalloc(sizeof(Term));
	*term = (Term){ .master = -1, .ctype = 2, .fg = deffg, .bg = defbg,
		.title = "chitan" };
	term->gl = &term->g[0];

	/* スクリーンバッファの初期化 */
	row = row < bufsize ? row : bufsize;
	term->ori = term->alt = (struct ScrBuf){
		.firstline = 0,
		.totallines = row,
		.maxlines = bufsize,
		.rows = row, .cols = col,
		.scrs = 0, .scre = row - 1,
	};
	term->ori.lines = xmalloc(term->ori.maxlines * sizeof(Line *));
	term->alt.lines = xmalloc(term->alt.maxlines * sizeof(Line *));
	term->sb = &term->ori;
	for (i = 0; i < term->ori.maxlines; i++)
		term->ori.lines[i] = allocLine();
	for (i = 0; i < term->alt.maxlines; i++)
		term->alt.lines[i] = allocLine();

	/* リードバッファの初期化 */
	term->readbuf[0] = '\0';

	/* モードの初期化 */
	initMode(term);
	term->appkeypad = 1;

	/* カラーパレットの初期化 */
	setDefaultPalette(term->palette);
	setDefaultPalette(term->def_palette);

	/* 疑似端末マスタデバイスを開く */
	errno = -1;
	if ((term->master = posix_openpt(O_RDWR | O_NOCTTY)) < 0)
		goto FAIL;
	if ((sname = ptsname(term->master)) == NULL)
		goto FAIL;
	if (grantpt(term->master) < 0)
		goto FAIL;
	if (unlockpt(term->master) < 0)
		goto FAIL;

	/* forkしてslave側のプロセスを起動 */
	switch (term->pid = fork()) {
	case -1:/* 失敗 */
		goto FAIL;
		break;

	case 0: /* slave側 */
		close(term->master);

		if ((slave = open(sname, O_RDWR)) < 0)
			errExit("open slave failed.\n");
		dup2(slave, 0);
		dup2(slave, 1);
		dup2(slave, 2);
		if (STDERR_FILENO < slave)
			close(slave);

		if (setsid() < 0)
			fatal("setsid failed.\n");
		if (ioctl(0, TIOCSCTTY) < 0)
			fprintf(stderr, "TIOCSCTTY failed.\n");

		setenv("TERM", "chitan-256color", 1);
		execvp(program, cmd);
		fatal("exec failed.\n");

	default: /* master側 */
		setWinSize(term, row, col, 0, 0);
	}

	return term;

FAIL:
	closeTerm(term);
	return NULL;
}

void
setDefaultPalette(Color *palette)
{
	const Color colors[16] = {
		BG_1,    RED,    GREEN,    YELLOW,    BLUE,    MAGENTA,    CYAN, FG_0,
		BG_2, BR_RED, BR_GREEN, BR_YELLOW, BR_BLUE, BR_MAGENTA, BR_CYAN, FG_1
	};
	const unsigned int vals[6] = {0x00, 0x5f, 0x87, 0xaf, 0xd7, 0xff};
	int i;

	/* 16 colors */
	memcpy(palette, colors, sizeof(colors));

	/* 216 colors */
	for (i = 0; i < 216; i++)
		palette[i + 16] = (0xff << 24) +
			(vals[(i / 36) % 6] << 16) +
			(vals[(i /  6) % 6] <<  8) +
			(vals[(i /  1) % 6] <<  0);

	/* Grayscale colors */
	for (i = 0; i < 24; i++)
		palette[i + 232] = 0x0a0a0a * i + 0xff080808;

	/* fg bg */
	palette[deffg] = FG_0;
	palette[defbg] = BG_0;
}

void
closeTerm(Term *term)
{
	int i;

	if (term == NULL)
		return;

	if (0 <= term->master)
		close(term->master);

	for (i = 0; i < term->ori.maxlines; i++)
		freeLine(term->ori.lines[i]);
	for (i = 0; i < term->alt.maxlines; i++)
		freeLine(term->alt.lines[i]);

	free(term->ori.lines);
	free(term->alt.lines);
	free(term);
}

ssize_t
readPty(Term *term)
{
	const char *head, *tail;
	ssize_t size;
	enum receive_mode old_mode;

	/* バッファを使い切ったら全部捨ててから読む */
	term->rblen = term->rblen < READ_SIZE ? term->rblen : 0;
	size = read(term->master, term->readbuf + term->rblen, READ_SIZE - term->rblen);

	if (size < 0)
		return size;

	head = term->readbuf;
	tail = term->readbuf + term->rblen + size;
	*(char *)tail = '\0';

	/* 受信モードに応じた処理 */
	do {
		old_mode = term->rcv;
		switch (term->rcv) {
		case RCV_NORMAL: head = readNormal(term, head, tail); break;
		default:         head = readCtlSeq(term, head, tail); break;
		}
	} while (old_mode != term->rcv);

	/* 残りをバッファの先頭に移す */
	memmove(term->readbuf, head, tail - head);
	term->rblen = tail - head;

	return size;
}

const char *
changeMode(Term *term, const char *head, const enum receive_mode rcv)
{
	/* 未対応の制御列 */
	term->err_cnt = 0;
	if (rcv != RCV_NORMAL)
		fprintf(stderr, "Unsupported %s: ", RCV[rcv]);
	if (term->rcv != RCV_NORMAL)
		fprintf(stderr, "\n");

	term->rcv = rcv;
	return head;
}

const char *
readNormal(Term *term, const char *head, const char *tail)
{
	const char *reading, *rest;

	for (reading = head; reading < tail && term->rcv == RCV_NORMAL;) {
		rest = IS_GC(*reading) ? GCs(term, reading) : CC(term, reading, tail);

		if (rest == NULL)
			break;
		else if (rest == reading)
			reading++;
		else
			head = reading = rest;
	}

	return head;
}

const char *
readCtlSeq(Term *term, const char *head, const char *tail)
{
	for (; head < tail; head++) {
		/* STが現れたら終了 */
		if (strncmp(head, "\e\\", 2) == 0)
			return changeMode(term, head + 2, RCV_NORMAL);

		/* OSCの場合、BELが現れたら終了 */
		if (term->rcv == RCV_OSC && *head == 0x07)
			return changeMode(term, head + 1, RCV_NORMAL);

		/* 末尾がESCの場合、次が\かもしれない */
		if (head == tail - 1 && *head == 0x1b)
			return head;

		/* SOSの場合、STとSOS以外は全て使用可能 */
		if (term->rcv == RCV_SOS && strncmp(head, "\eX", 2) != 0)
			continue;

		/* CAN/SUBで中断 */
		if (*head == 0x18 || *head == 0x1a)
			return head + 1;

		/* 使えない文字が現れたらエラーで終了 */
		if (!(BETWEEN(*head, 0x08, 0x0e) || IS_GC(*head))) {
			fprintf(stderr, "%s was interrupted by '%#x'\n",
				RCV[term->rcv], *head);
			return changeMode(term, head + 1, RCV_NORMAL);
		}

		/* 未対応の表示 */
		if (term->err_cnt < 60)
			fprintf(stderr, "%c", *head);
		if (term->err_cnt == 60)
			fprintf(stderr, "...");
		term->err_cnt++;
	}

	return tail;
}

void
removeCharFromReadbuf(Term *term, const char *target)
{
	memmove(term->readbuf + 1, term->readbuf, target - term->readbuf);
	term->readbuf[0] = 0x00;
}

const char *
GCs(Term *term, const char *head)
{
	const int len = strlen(head) + 1;
	char32_t decoded[len], *dp;
	const char *rest;
	Line *line;
	int index;
	int max = term->sb->cols - term->cx, wlen;
	int i;

	/* UTF32に変換 */
	rest = u8sToU32s(decoded, head, len);

	/* 図形文字集合が切り替えられていたら文字を置き換える */
	if (*term->gl)
		for (i = 0; i < len; i++)
			if (BETWEEN(decoded[i], 0x21, 0x7f))
				decoded[i] = (*term->gl)[decoded[i] - 0x21];

	for (dp = decoded; *dp != L'\0'; dp += MAX(0, wlen)) {
		/* 自動改行 */
		if (term->sb->am) {
			max = term->sb->cols;
			setCursorPos(term, 0, term->cy);
			linefeed(term);
		}

		/* 行が埋まる場合は自動改行を設定して行末までを書く */
		term->sb->am = DECMODE(term, 7) && max <= u32swidth(dp);
		wlen = term->sb->am ? getIndex(dp, max) : u32slen(dp);
		wlen = MAX(wlen, 1);

		/* 書き込む */
		if ((line = getLine(term->sb, term->cy))) {
			term->cx += putU32s(line, term->cx, dp, term->attr,
					term->fg, term->bg, wlen);
			index = getIndex(line->str, term->sb->cols);
			if (index < u32slen(line->str))
				line->str[index] = L'\0';
		}
	}

	return rest;
}

const char *
CC(Term *term, const char *head, const char *tail)
{
	/* C0 基本集合 */
	switch (*head) {
	case 0x00:                                              break; /* NUL */
	case 0x05: writePty(term, "", 0);                       break; /* ENQ */
	case 0x07: term->bell_cnt++;                            break; /* BEL */
	case 0x08: moveCursorPos(term, -1, 0, 0);               break; /* BS  */
	case 0x09: moveCursorPos(term, 8 - term->cx % 8, 0, 0); break; /* HT  */
	case 0x0a: linefeed(term);                              break; /* LF  */
	case 0x0b: linefeed(term);                              break; /* VT  */
	case 0x0c: linefeed(term);                              break; /* FF  */
	case 0x0d: setCursorPos(term, 0, term->cy);             break; /* CR  */
	case 0x0e: term->gl = &term->g[1];                      break; /* SO  */
	case 0x0f: term->gl = &term->g[0];                      break; /* SI  */
	case 0x18:                                              break; /* CAN */
	case 0x1a:                                              break; /* SUB */
	case 0x1b: return ESC(term, head + 1, tail);                   /* ESC */
	case 0x7f:                                              break; /* DEL */
	default: fprintf(stderr, "Unsupported C0: (%#x)\n", *head);    /* etc */
	}

	return head + 1;
}

const char *
ESC(Term *term, const char *head, const char *tail)
{
	const struct ScrBuf *sb = term->sb;

	if (tail <= head)
		return NULL;

	/* ESC以外の制御文字が挟まっていたら、それを処理してからやり直す */
	if (*head < 0x20 && *head != 0x1b) {
		CC(term, head, tail);
		removeCharFromReadbuf(term, head);
		return ESC(term, head + 1, tail);
	}

	switch (*head) {
	case 0x24: /* DESIGGNAE MULTIBYTE */
	case 0x28: /* G0-DESIGGNAE 94-SET */
	case 0x29: /* G1-DESIGGNAE 94-SET */
	case 0x2a: /* G2-DESIGGNAE 94-SET */
	case 0x2b: /* G3-DESIGGNAE 94-SET */
	case 0x2c: /* G0-DESIGGNAE 96-SET (使用しない) */
	case 0x2d: /* G1-DESIGGNAE 96-SET */
	case 0x2e: /* G2-DESIGGNAE 96-SET */
	case 0x2f: /* G3-DESIGGNAE 96-SET */
		return designateCharSet(term, head, tail);

	case 0x3d: /* DECKPAM */
	case 0x3e: /* DECKPNM */
		term->appkeypad = *head == 0x3d ? 2 : 0;
		break;

	case 0x4d: /* RI */
		if (term->cy == sb->scrs)
			areaScroll(term, sb->scrs, sb->scre, -1);
		else if (0 < term->cy)
			term->cy--;
		break;

	case 0x50: return changeMode(term, head + 1, RCV_DCS);  /* DCS */
	case 0x58: return changeMode(term, head + 1, RCV_SOS);  /* SOS */
	case 0x5b: return        CSI(term, head + 1, tail);     /* CSI */
	case 0x5d: return        OSC(term, head + 1, tail);     /* OSC */
	case 0x5e: return changeMode(term, head + 1, RCV_PM);   /* PM  */
	case 0x5f: return changeMode(term, head + 1, RCV_APC);  /* APC */
	case 0x6b: return      ESC_k(term, head + 1, tail);     /* k   */
	case 0x00: return        ESC(term, head + 1, tail);     /* NUL */

	default:
		/* 中断 */
		if (*head == 0x18 || *head == 0x1a)
			return head + 1;
		/* 無効 */
		if (!BETWEEN(*head, 0x20, 0x7f)) {
			fprintf(stderr, "Invalid ESC Seq: ESC (%#04x)\n", *head);
			return head;
		}
		/*
		 * 未対応
		 *
		 * 0x20-0x2f   nF型
		 * 0x30-0x3f   Fp/3Fp型 私用制御機能
		 * 0x40-0x5f   Fe型     C1 補助集合
		 * 0x60-0x7e   Fs型     標準単独制御機能
		 */
		fprintf(stderr, "Unsupported ESC Seq: %c(%#04x)\n", *head, *head);
	}

	return head + 1;
}

const char *
CSI(Term *term, const char *head, const char *tail)
{
	const struct ScrBuf *sb = term->sb;
	const char *param, *inter, *p;
	int p_len, i_len;
	char final;
	Line *line;
	int i, a, b, len, index = 0;
	char buf[12];

	/* パラメタバイト */
	for (p_len = 0; BETWEEN(head[p_len], 0x30, 0x40); p_len++);
	param = head + index;
	index += p_len;

	/* 中間バイト */
	for (i_len = 0; BETWEEN(head[index + i_len], 0x20, 0x30); i_len++);
	inter = head + index;
	index += i_len;

	if (tail <= head + index)
		return NULL;

	/* 終端バイト */
	final = head[index];

	/* ESC以外の制御文字が挟まっていたら、それを処理してからやり直す */
	if (final < 0x20 && final != 0x1b) {
		CC(term, head + index, tail);
		removeCharFromReadbuf(term, head + index);
		return CSI(term, head + 1, tail);
	}

	/* 中間バイトがSPのもの */
	if (0 < i_len && inter[0] == ' ') {
		switch (final) {
		case 0x71: /* DECSCUSR カーソル形状設定 */
			if (atoi(param) < 7)
				term->ctype = atoi(param);
			break;

		default: /* 未対応 */
			goto UNKNOWN;
		}

		return head + index + 1;
	}

	/* 中間バイトが$のもの */
	if (0 < i_len && inter[0] == '$') {
		switch (final) {
		case 0x70: /* DECRQM モード要求 */
			a = (*param == '?') ?
				term->decmode[atoi(param + 1)] :
				term->mode[atoi(param)];
			snprintf(buf, sizeof(buf), "\e[%.*s;%d$y", p_len, param, a);
			writePty(term, buf, strlen(buf));

			/* 未対応モード */
			if (a == 0)
				fprintf(stderr, "Unsupported Mode: %s\e[m %.*s\n",
						"\e[33mDECRQM", p_len, param);
			break;

		default: /* 未対応 */
			goto UNKNOWN;
		}

		return head + index + 1;
	}

	/* その他の中間バイトを持つもの */
	if (0 < i_len)
		goto UNKNOWN;

	/* 中間バイトがないもの */
	switch (final) {
	case 0x40: /* ICH 文字挿入 */
		if ((line = getLine(sb, term->cy))) {
			len = MAX(atoi(param), 1);
			char32_t str[len];
			INIT(str, L' ');
			insertU32s(line, getIndex(line->str, term->cx),
					str, NONE, deffg, defbg, len);
		}
		break;

		/* カーソル移動 */
	case 0x41: moveCursorPos(term, 0, -MAX(atoi(param), 1), 1); break; /* CUU */
	case 0x42: moveCursorPos(term, 0,  MAX(atoi(param), 1), 1); break; /* CUD */
	case 0x43: moveCursorPos(term,  MAX(atoi(param), 1), 0, 0); break; /* CUF */
	case 0x44: moveCursorPos(term, -MAX(atoi(param), 1), 0, 0); break; /* CUB */

	case 0x45: /* CNL カーソル復帰行前進 */
		moveCursorPos(term, -term->cx, MAX(atoi(param), 1), 1);
		break;

	case 0x46: /* CPL カーソル復帰行後退 */
		moveCursorPos(term, -term->cx, -MAX(atoi(param), 1), 1);
		break;

	case 0x47: /* CHA カーソル文字位置決め */
		setCursorPos(term, atoi(param) - 1, term->cy);
		break;

	case 0x48: /* CUP カーソル位置決め */
	case 0x66: /* HVP 文字位置行位置決め */
		p = strpbrk(param, ";");
		b = atoi(param) - 1;
		a = p && (p < param + p_len) ? atoi(p + 1) - 1 : 0;
		if (DECMODE(term, 6))
			b = MIN(b + term->sb->scrs, term->sb->scre);
		setCursorPos(term, a, b);
		break;

	case 0x4a: /* ED ページ内消去 */
		switch (*param) {
		default:
		case '0':
			line = getLine(sb, term->cy);
			if (line && 0 < (len = sb->cols - term->cx))
				putSPCs(line, term->cx, term->bg, len);
			a = term->cy + 1;
			b = sb->rows;
			break;
		case '1':
			a = 0;
			b = term->cy;
			if ((line = getLine(sb, term->cy)))
				putSPCs(line, 0, term->bg, term->cx + 1);
			break;
		case '2':
			a = 0;
			b = sb->rows;
			break;
		}
		for (i = a; i < b; i++)
			if ((line = getLine(sb, i)))
				PUT_NUL(line, 0);
		break;

	case 0x4b: /* EL 行内消去 */
		if (!(line = getLine(sb, term->cy)))
			break;
		switch (*param) {
		default:
		case '0':
			if (0 < (len = sb->cols - term->cx))
				putSPCs(line, term->cx, term->bg, len);
			break;
		case '1':
			putSPCs(line, 0, term->bg, term->cx + 1);
			break;
		case '2':
			putSPCs(line, 0, term->bg, sb->cols);
			break;
		}
		break;

	case 0x4c: /* IL 行挿入 */
		if (BETWEEN(term->cy, sb->scrs, sb->scre + 1))
			areaScroll(term, term->cy, sb->scre, -MAX(atoi(param), 1));
		break;

	case 0x4d: /* DL 行削除 */
		if (BETWEEN(term->cy, sb->scrs, sb->scre + 1))
			areaScroll(term, term->cy, sb->scre, MAX(atoi(param), 1));
		break;

	case 0x50: /* DCH 文字削除 */
		if ((line = getLine(sb, term->cy)))
			eraseInLine(line, term->cx, MAX(atoi(param), 1));
		break;

	case 0x53: /* SU スクロール上 */
		if (0 < p_len && ';' < *param)
			goto UNKNOWN;
		areaScroll(term, sb->scrs, sb->scre, MAX(atoi(param), 1));
		break;

	case 0x54: /* SD スクロール下 */
		if (0 < p_len && ';' < *param)
			goto UNKNOWN;
		areaScroll(term, sb->scrs, sb->scre, -MAX(atoi(param), 1));
		break;

	case 0x58: /* ECH 文字消去 */
		if ((line = getLine(sb, term->cy)))
			putSPCs(line, term->cx, term->bg, atoi(param));
		break;

	case 0x63: /* DA 装置識別 */
		if (0 < p_len && ';' < *param)
			goto UNKNOWN;
		if (param[0] == '\0' || param[0] == '0')
			writePty(term, "\e[?6c", 5);
		break;

	case 0x64: /* VPA 行位置決め */
		a = atoi(param) - 1;
		if (DECMODE(term, 6))
			a = MIN(a + term->sb->scrs, term->sb->scre);
		setCursorPos(term, term->cx, a);
		break;

	case 0x68: /* SM DECSET モードセット */
	case 0x6c: /* RM DECRST モードリセット */
		p = param + (*param == '?');
		while (p < param + p_len) {
			a = strtol(p, (char **)&p, 10);
			p++;
			if (*param == '?')
				setDECMode(term, a, final == 0x68);
			else
				   setMode(term, a, final == 0x68);
		}
		break;

	case 0x6d: /* SGR 表示様式選択 */
		if (0 < p_len && ';' < *param)
			goto UNKNOWN;
		setSGR(term, (char *)param, p_len);
		break;

	case 0x72: /* DECSTBM スクロール範囲設定 */
		if (0 < p_len && ';' < *param)
			goto UNKNOWN;
		p = strpbrk(param, ";");
		a = atoi(param);
		b = p && (p < param + p_len) ? atoi(p + 1) : sb->rows;
		if (b <= a)
			break;
		term->sb->scrs = CLIP(a, 1, sb->rows) - 1;
		term->sb->scre = CLIP(b, 1, sb->rows) - 1;
		setCursorPos(term, 0, DECMODE(term, 6) ? term->sb->scrs : 0);
		break;

	default: /* 未対応 */
		goto UNKNOWN;
	}

	return head + index + 1;

UNKNOWN:
	/* 中断 */
	if (final == 0x18 || final == 0x1a)
		return head + index + 1;
	/* 無効 */
	if (!BETWEEN(final, 0x40, 0x7f)) {
		fprintf(stderr, "Invalid CSI: [%.*s][%.*s](%#04x)\n",
				p_len, param, i_len, inter, final);
		return head + index;
	}
	/* 未対応 */
	fprintf(stderr, "Unsupported CSI: [%.*s][%.*s]%c(%#04x)\n",
			p_len, param, i_len, inter, final, final);
	return head + index + 1;
}

const char *
ESC_k(Term *term, const char *head, const char *tail)
{
	const char *p;
	int title_len;

	for (p = head; p < tail; p++) {
		/* ST(ESC \)で終了 */
		if (strncmp(p, "\e\\", 2) == 0) {
			title_len = MIN(p - head, TITLE_MAX - 1);
			strncpy(term->title, head, title_len);
			term->title[title_len] = '\0';
			return p + 2;
		}

		/* CAN/SUBで中断 */
		if (*p == 0x18 || *p == 0x1a)
			return p + 1;

		/* 使用可能な文字か確認 */
		if (*p == 0x00 || BETWEEN(*p, 0x08, 0x0e) || IS_GC(*p))
			continue;

		/* エラー */
		fprintf(stderr, "ESC k \"%.*s\" was interrupted by '%#x'\n",
				(int)(p - head), head, *p);
		return p;
	}

	return NULL;
}

const char *
OSC(Term *term, const char *head, const char *tail)
{
	char payload[tail - head + 1];
	const char *p;

	/* OSC1337の場合は受信モード変更 */
	if (strchr(head, ';') && strtol(head, NULL, 10) == 1337)
		return changeMode(term, head, RCV_OSC);

	/* その他は全部読んでから解釈する */
	for (p = head; p < tail; p++) {
		/* ST(ESC \)またはBELで終了 */
		if (strncmp(p, "\e\\", 2) == 0 || *p == 0x07) {
			strncpy(payload, head, p - head);
			payload[p - head] = '\0';
			interpretOSC(term, payload);
			return p + (*p == 0x07 ? 1 : 2);
		}

		/* 末尾がESCの場合、次が\かもしれない */
		if (head == tail - 1 && *head == 0x1b)
			return NULL;

		/* NULがあったら取り除いて読み直す */
		if (*p == 0x00) {
			removeCharFromReadbuf(term, p);
			return OSC(term, head + 1, tail);
		}

		/* CAN/SUBで中断 */
		if (*p == 0x18 || *p == 0x1a)
			return p + 1;

		/* 使用可能な文字か確認 */
		if (IS_GC(*p))
			continue;

		/* エラー */
		fprintf(stderr, "OSC \"%.*s\" was interrupted by '%#x'\n",
				(int)(p - head), head, *p);
		return p;
	}

	return NULL;
}

void
interpretOSC(Term *term, char *payload)
{
	char *spec, *endptr, res[28], *err = payload;
	char *r, *g, *b;
	Color color = 0;
	int pn, pc, i;

	pn = *payload != '\0' ? strtol(payload, &payload, 10) : -1;
	payload += *payload == ';';
	switch (pn) {
	case 0:  /* タイトル */
		strncpy(term->title, payload, TITLE_MAX - 1);
		return;

	case 4:  /* 色設定 */
		pc = strtol(payload, &payload, 10);
		payload += *payload == ';';
	case 10: /* 文字色設定 */
	case 11: /* 背景色設定 */
		switch (pn) {
		case 10: pc = deffg;    break;
		case 11: pc = defbg;    break;
		}
		if (pn == 4 && !BETWEEN(pc, 0, 256)) {
			fprintf(stderr, "Invalid pallet number: %d\n", pc);
			return;
		}
		spec = payload;
		while (BETWEEN(*payload, 0x20, 0x3a) ||
		       BETWEEN(*payload, 0x3c, 0x7f) ||
		       BETWEEN(*payload, 0x08, 0x0e))
			payload++;
		payload += *payload == ';';
		if (spec == NULL) {
			return;
		} else if (strncmp(spec, "#", 1) == 0) {        /* #rrggbb形式 */
			color = strtol(&spec[1], &endptr, 16);
			if (endptr != &spec[7] || spec[7] != '\0')
				return;
		} else if (strncmp(spec, "rgb:", 4) == 0) {     /* rgb:rr/gg/bb形式 */
			r = strtok(&spec[4], "/");
			g = strtok(NULL, "/");
			b = strtok(NULL, "/");
			if (!(r && g && b))
				return;
			color = ((0xff & strtol(r, NULL, 16)) << 16) +
			        ((0xff & strtol(g, NULL, 16)) << 8) +
			        ((0xff & strtol(b, NULL, 16)));
		} else if (strncmp(spec, "rgbi:", 5) == 0) {    /* rgbi:r/g/b形式 */
			r = strtok(&spec[5], "/");
			g = strtok(NULL, "/");
			b = strtok(NULL, "/");
			if (!(r && g && b))
				return;
			color = ((0xff & (int)(0xff * atof(r))) << 16) +
			        ((0xff & (int)(0xff * atof(g))) << 8) +
			        ((0xff & (int)(0xff * atof(b))));
		} else if (strncmp(spec, "reset", 6) == 0) {    /* 元の色に戻す */
			color = term->def_palette[pc];
		} else if (strncmp(spec, "?", 2) == 0) {        /* 現在の値を返す */
			if (pn == 4)
				snprintf(res, 8, "\e]%d;%d", pn, pc);
			else
				snprintf(res, 8, "\e]%d", pn);
			snprintf(strchr(res, '\0'), 21, ";rgb:%04x/%04x/%04x\a",
					  RED(term->palette[pc]) * 257,
					GREEN(term->palette[pc]) * 257,
					 BLUE(term->palette[pc]) * 257);
			writePty(term, res, strlen(res));
			return;
		}
		/* 色をパレットに書き込む */
		term->palette[pc] &= 0xff000000;
		term->palette[pc] |= color;
		term->palette_cnt++;
		return;

	case 104:/* 元の色に戻す */
		pc = *payload != '\0' ? strtol(payload, &payload, 10) : -1;
		payload += *payload == ';';
	case 110:/* 文字色を元の色に戻す */
	case 111:/* 背景色を元の色に戻す */
		switch (pn) {
		case 110: pc = deffg;                    break;
		case 111: pc = defbg;                    break;
		}
		if (pn == 104 && 255 < pc) {
			fprintf(stderr, "Invalid pallet number: %d\n", pc);
			return;
		}
		/* パレット番号の指定がない場合は全部戻す */
		if (pn == 104 && pc < 0)
			for (i = 0; i < 256; i++)
				term->palette[i] = term->def_palette[i];
		else
			term->palette[pc] = term->def_palette[pc];
		term->palette_cnt++;
		return;
	}

	/* 未対応 */
	fprintf(stderr, "Unsupported OSC: %s\n", err);
	return;
}

void
linefeed(Term *term)
{
	struct ScrBuf *sb = term->sb;

	if (term->cy == sb->scre)
		areaScroll(term, sb->scrs, sb->scre, 1);
	else if (term->cy < sb->rows - 1)
		term->cy++;
	term->sb->am = 0;
}

void
setCursorPos(Term *term, int cx, int cy)
{
	term->cx = CLIP(cx, 0, term->sb->cols - 1);
	term->cy = CLIP(cy, 0, term->sb->rows - 1);
	term->sb->am = 0;
}

void
moveCursorPos(Term *term, int dx, int dy, int checkscr)
{
	term->cx = CLIP(term->cx + dx, 0, term->sb->cols - 1);
	term->cy = CLIP(term->cy + dy, 0, term->sb->rows - 1);
	if (checkscr)
		term->cy = CLIP(term->cy, term->sb->scrs, term->sb->scre);
	term->sb->am = 0;
}

void
areaScroll(Term *term, int first, int last, int num)
{
	struct ScrBuf *sb = term->sb;
	const int area = last - first + 1;
	Line *tmp[area];
	int index, index2;
	int i;

	if (first < 0 || last < first || sb->rows < last)
		return;

	num = CLIP(num, -sb->rows, sb->rows);

	/* 画面上端から行が押し出される場合 */
	if (0 < num && first == 0) {
		sb->firstline += num;
		sb->totallines = MAX(sb->totallines, sb->firstline + sb->rows);
		return areaScroll(term, last + 1 - num, sb->rows - 1, -num);
	}

	/* スクロール範囲にある行を取得 */
	for (i = 0; i < area; i++) {
		index = sb->firstline + first + i;
		tmp[i] = LINE(sb, index);
	}

	/* スクロール後の状態に書き換える */
	for (i = 0; i < area; i++) {
		index = sb->firstline + first + i;
		index2 = (i + num) % area;
		LINE(sb, index) = tmp[index2 < 0 ? index2 + area : index2];
		if (i + num < 0 || area <= i + num)
			PUT_NUL(LINE(sb, index), 0);
	}
}

void
initMode(Term *term)
{
	memset(term->mode, 0, 64);
	memset(term->decmode, 0, 8800);

	/* Termで対応しているモード */
	term->decmode[6]    = 2;        /* Origin Mode */
	term->decmode[7]    = 1;        /* Auto-Wrap */
	term->decmode[12]   = 2;        /* Start blinking cursor */
	term->decmode[9]    = 1;        /* Mouse Tracking - X10 */
	term->decmode[1000] = 2;        /* Mouse Tracking - normal */
	term->decmode[1002] = 2;        /* Mouse Tracking - button */
	term->decmode[1003] = 2;        /* Mouse Tracking - any */
	term->decmode[1005] = 4;        /* Mouse Tracking - UTF-8 (非対応) */
	term->decmode[1006] = 2;        /* Mouse Tracking - SGR */
	term->decmode[1015] = 4;        /* Mouse Tracking - urxvt (非対応) */
	term->decmode[1047] = 2;        /* Alternate Screen Buffer */
	term->decmode[1049] = 2;        /* Alternate Screen Buffer clear */
}

void
setMode(Term *term, unsigned int num, bool flag)
{
	/* 未対応 */
	if (sizeof(term->mode) <= num || term->mode[num] == 0) {
		fprintf(stderr, "Unsupported Mode: %s\e[m %d\n",
				flag ? "\e[32mSM" : "\e[31mRM", num);
		return;
	}

	term->mode[num] = flag ? 1 : 2;
}

void
setDECMode(Term *term, unsigned int num, bool flag)
{
	struct ScrBuf *oldsb;
	Line *line;
	int i;

	/* 未対応 */
	if (sizeof(term->decmode) <= num || term->decmode[num] == 0) {
		fprintf(stderr, "Unsupported Mode: %s\e[m %d\n",
				flag ? "\e[32mDECSET" : "\e[31mDECRST", num);
		return;
	}

	/* 変更不可 */
	if (2 < term->decmode[num])
		return;

	/* 対応 */
	switch (num) {
	case 7:    /* Auto-Wrap */
		term->sb->am = 0;
		break;

	case 12:   /* Start blinking cursor */
		term->ctype = (MAX(term->ctype - 1, 0) & ~1) + !flag + 1;
		break;

	case 1047:  /* Alternate Screen Buffer */
	case 1049:  /* Alternate Screen Buffer clear */
		oldsb = term->sb;
		term->sb = flag ? &term->alt : &term->ori;

		if (oldsb == term->sb)
			break;

		if (flag) {
			term->svx = term->cx;
			term->svy = term->cy;
			if (num == 1049)
				for (i = 0; i < term->sb->rows; i++)
					if ((line = getLine(term->sb, i)))
						PUT_NUL(line, 0);
		} else {
			setCursorPos(term, term->svx, term->svy);
		}

		setScrBufSize(term, oldsb->rows, oldsb->cols);
		break;
	}

	term->decmode[num] = flag ? 1 : 2;
}

ssize_t
writePty(Term *term, const char *buf, size_t n)
{
	return write(term->master, buf, n);
}

void
setWinSize(Term *term, int row, int col, int xpixel, int ypixel)
{
	struct winsize ws;

	row = CLIP(row, 1, term->sb->maxlines);
	col = MAX(col, 3);
	ws = (struct winsize){ row, col, xpixel, ypixel };

	if (term->sb->rows != row || term->sb->cols != col)
		setScrBufSize(term, row, col);
	ioctl(term->master, TIOCSWINSZ, &ws);
}

void
setScrBufSize(Term *term, int row, int col)
{
	struct ScrBuf *sb = term->sb;
	int newfst = sb->firstline;

	/* 行数が減ってカーソルが画面外に出たとき */
	if (row < sb->rows && row - 1 < term->cy)
		newfst = sb->firstline + (term->cy - row) + 1;
	/* 行数が増えたとき */
	if (sb->rows < row) {
		newfst = MAX(sb->firstline - (row - sb->rows), 0);
		newfst = MAX(sb->totallines - sb->maxlines, newfst);
		sb->totallines = MAX(newfst + row, sb->totallines);
	}

	/* 画面サイズ変更 */
	sb->rows = row;
	sb->cols = col;
	sb->scrs = 0;
	sb->scre = row - 1;

	/* firstlineの変更とカーソル移動を実行 */
	if (sb->firstline != newfst) {
		moveCursorPos(term, 0, sb->firstline - newfst, 0);
		sb->firstline = newfst;
	}
}

void
reportMouse(Term *term, int btn, int release, int mx, int my)
{
	char buf[40];
	int len = 0;
	enum { normal, button, any } type;

	/* ホイールのreleaseは報告しない */
	if ((btn & WHEEL) && release)
		return;

	/* MOVEは別のセルに移動したときだけ報告 */
	if (btn & MOVE && term->oldmx == mx && term->oldmy == my)
		return;
	term->oldmx = mx;
	term->oldmy = my;

	/* 対象外のイベントは報告しない */
	type = (btn & MOVE) ?  ((btn & 3) == 3) ?  any : button : normal;
	if (!(DECMODE(term, 1000) && type <= normal) &&
	    !(DECMODE(term, 1002) && type <= button) &&
	    !(DECMODE(term, 1003) && type <= any   ))
		return;

	/* 報告を実行 */
	if (DECMODE(term, 1006)) {
		/* SGR */
		len = snprintf(buf, sizeof(buf), "\e[<%d;%d;%d%c",
				btn, mx + 1, my + 1, release ? 'm' : 'M');
	} else if (DECMODE(term, 9)) {
		/* X10 */
		if (!BETWEEN(btn, 0, 255 - 32) ||
		    !BETWEEN( mx, 0, 255 - 32) ||
		    !BETWEEN( my, 0, 255 - 32))
			return;
		len = snprintf(buf, sizeof(buf), "\e[M%c%c%c",
				(release ? 3 : btn) + 32, mx + 33, my + 33);
	}
	if (0 < len)
		writePty(term, buf, len);
}

void
setSGR(Term *term, char *param, size_t len)
{
	char *p = param;
	int n;

	do {
		n = (*p == ';' || *p == '\0') ? 0 : strtol(p, &p, 10);
		p += *p == ';';

		/* すべての効果を取り消す */
		if (n == 0) {
			term->attr = 0;
			term->fg = deffg;
			term->bg = defbg;
		}

		/* 属性 */
		if (BETWEEN(n, 1, 10))
			term->attr |= 1 << (n - 1);
		switch (n) {
		case 21: term->attr |= DULINE;                  break;
		case 22: term->attr &= ~(BOLD | FAINT);         break;
		case 23: term->attr &= ~ITALIC;                 break;
		case 24: term->attr &= ~(ULINE | DULINE);       break;
		case 25: term->attr &= ~(BLINK | RAPID);        break;
		case 27: term->attr &= ~NEGA;                   break;
		case 28: term->attr &= ~CONCEAL;                break;
		case 29: term->attr &= ~STRIKE;                 break;
		}

		/* フォント */
		if (BETWEEN(n, 10, 21))
			fprintf(stderr, "font:%d\n", n - 10);

		/* 文字色 */
		if (BETWEEN(n, 30, 38))
			term->fg = n - 30;
		if (BETWEEN(n, 90, 98))
			term->fg = n - 82;
		if (n == 38)
			setSGRColor(&term->fg, &p, param);
		if (n == 39)
			term->fg = deffg;

		/* 背景色 */
		if (BETWEEN(n, 40, 48))
			term->bg = n - 40;
		if (BETWEEN(n, 100, 108))
			term->bg = n - 92;
		if (n == 48)
			setSGRColor(&term->bg, &p, param);
		if (n == 49)
			term->bg = defbg;

		/* その他の効果 */
		if (BETWEEN(n, 51, 70) && n != 65)
			fprintf(stderr, "effect:%d\n", n);
		if (n == 65)
			fprintf(stderr, "cancel effect: %d\n", n);
	} while (('0' <= *p && *p <= '9') || *p == ';');
}

void
setSGRColor(Color *dst, char **p, const char *param)
{
	int n, r, g, b;

	n = strtol(*p, p, 10);
	*p += **p == ';';

	if (n == 5) {
		/* 256 color */
		n = strtol(*p, p, 10);
		*p += **p == ';';
		if (n < PALETTE_SIZE)
			*dst = n;
		else
			fprintf(stderr, "Invalid pallet number: %d\n", n);
	} else if (n == 2) {
		/* true color */
		r = strtol(*p, p, 10); *p += **p == ';';
		g = strtol(*p, p, 10); *p += **p == ';';
		b = strtol(*p, p, 10); *p += **p == ';';
		if (r < 256 && g < 256 && b < 256)
			*dst = (0xff << 24) + (r << 16) + (g << 8) + b;
		else
			fprintf(stderr, "Invalid Color: %d;%d;%d\n", r, g, b);
	} else {
		fprintf(stderr, "Unsupported SGR: %s\n", param);
	}
}

const char *
designateCharSet(Term *term, const char *head, const char *tail)
{
	/* 94文字集合 */
	static const char32_t * const cset94[256] = {
		/* DEC Special Graphics Characters */
		['0'] = (char32_t *)
			L"!\"#$%&'()*+,-./"
			L"0123456789:;<=>?"
			L"@ABCDEFGHIJKLMNO"
			L"PQRSTUVWXYZ[\\]^ "
			L"◆▒␉␌␍␊°±␤␋┘┐┌└┼⎺"
			L"⎻─⎼⎽├┤┴┬│≤≥π≠£·",
	};
	char *size[] = {"94", "96", "94x94", "96x96"};
	int multi = 0, gnum, set96;
	const char *name;

	/* 複数バイトかどうか */
	multi = (head[0] == 0x24) ;
	if (multi && tail <= ++head)
		return NULL;

	/* バンク番号と94文字集合か96文字集合か */
	if (BETWEEN(head[0], 0x28, 0x30)) {
		gnum = head[0] - 0x28;
		set96 = (0x2c <= gnum);
		gnum %= 4;
		if (tail <= ++head)
			return NULL;
	} else if (BETWEEN(head[0], 0x40, 0x43)) {
		gnum = 0;
		set96 = 0;
	} else {
		return head;
	}

	/* 図形文字集合名 */
	name = head;
	if (strchr("\"%`&", name[0]))
		if (tail <= ++head)
			return NULL;

	/* 設定する */
	term->g[gnum] = NULL;

	if (!multi && !set96 && !strchr("\"%`&", name[0]))
		term->g[gnum] = cset94[(unsigned int)name[0]];

	if (!term->g[gnum] && name[0] != 'B')
		fprintf(stderr, "Unsupported CharSet. (%s %c%c)\n",
				size[multi + set96 * 2], name[0],
				strchr("\"%`&", name[0]) ? name[1] : '\0');

	return head + 1;
}

Line *
getLine(const ScrBuf *sb, int row)
{
	const int index = sb->firstline + row;
	const int oldest = MAX(sb->totallines - sb->maxlines, 0);

	if (index < oldest || sb->totallines <= index || sb->rows <= row)
		return NULL;

	return LINE(sb, index);
}

void
getLines(const ScrBuf *sb, Line **lines, int len, int scr, const Selection *sel)
{
	Line *line;
	int i, j, s, e, a, b, li, ri, line_len;

	/* 指定された範囲をコピー */
	for (i = 0; i < len; i++) {
		if ((line = getLine(sb, i - scr)))
			linecpy(lines[i], line);
		else
			PUT_NUL(lines[i], 0);
	}

	/* selectionの範囲を反転色にする */
	if (sel == NULL || sel->sb != sb)
		return;
	s = MIN(sel->aline, sel->bline) - sb->firstline + scr;
	e = MAX(sel->aline, sel->bline) - sb->firstline + scr;
	for (i = MAX(s, 0); i < MIN(e + 1, len); i++) {
		a = 0;
		b = sb->cols + 2;

		if (sel->rect || (sel->aline == sel->bline)) {
			a = MIN(sel->acol,  sel->bcol);
			b = MAX(sel->acol,  sel->bcol);
		} else if (i == s) {
			a = sel->aline < sel->bline ? sel->acol : sel->bcol;
		} else if (i == e) {
			b = sel->aline < sel->bline ? sel->bcol : sel->acol;
		}

		li = getIndex(lines[i]->str, a);
		ri = getIndex(lines[i]->str, b);

#define DELI(n) (isDelimiter(lines[i]->str[n]))
		if (sel->unit == WORDS) {
			line_len = u32slen(lines[i]->str) - 1;
			if (!DELI(li))
				for (;  0 < li       && !DELI(li - 1); li--);
			if (!DELI(ri))
				for (; ri < line_len && !DELI(ri + 1); ri++);
			ri++;
		}
#undef DELI
		if (sel->unit == LINES) {
			li = 0;
			ri = u32slen(lines[i]->str);
		}

		ri = MIN(ri, u32slen(lines[i]->str));
		for (j = li; j < ri; j++)
			lines[i]->attr[j] ^= NEGA;
	}
}

void
setSelection(Selection *sel, ScrBuf *sb, int row, int col, bool start, bool rect, enum select_unit unit)
{
	Line *line;
	int s, e, i;

	/* 範囲をセット */
	if (start) {
		sel->sb = sb;
		sel->acol  = MAX(col,  0);
		sel->aline = MAX(row + sb->firstline, 0);
	} else if (sel->sb != sb) {
		return;
	}
	sel->bcol  = MAX(col,  0);
	sel->bline = MAX(row + sb->firstline, 0);
	sel->rect = rect;
	sel->unit = unit;

	/* 行のバージョンを記録 */
	s = MIN(sel->aline, sel->bline);
	e = MAX(sel->aline, sel->bline);
	sel->vers = xrealloc(sel->vers, (e - s + 1) * sizeof(int));
	for (i = 0; i <= e - s; i++)
		if ((line = getLine(sb, s - sb->firstline + i)))
			sel->vers[i] = line->ver;
}

bool
checkSelection(Selection *sel)
{
	const int s = MIN(sel->aline, sel->bline);
	const int e = MAX(sel->aline, sel->bline);
	Line *line;
	int i, first = sel->sb->firstline;

	for (i = 0; i <= e - s; i++) {
		line = getLine(sel->sb, s - first + i);
		if (line != NULL && line->ver != sel->vers[i])
			return true;
	}

	return false;
}

void
copySelection(Selection *sel, char **dst)
{
	int len = 256;
	char32_t *cp, *copy = xmalloc(len * sizeof(copy[0]));
	const int firstline = MIN(sel->aline, sel->bline);
	const int lastline  = MAX(sel->aline, sel->bline);
	const int left      = MIN(sel->acol,  sel->bcol);
	const int right     = MAX(sel->acol,  sel->bcol);
	Line *line;
	int i, l, r, line_len;

	copy[0] = L'\0';

	/* 選択範囲の文字列(UTF32)を読み出してコピー */
	for(i = firstline; i <= lastline; i++) {
		if (!(line = getLine(sel->sb, i - sel->sb->firstline)))
			continue;

		l = MIN(getIndex(line->str,  left), u32slen(line->str));
		r = MIN(getIndex(line->str, right), u32slen(line->str));

#define DELI(n) (isDelimiter(line->str[n]))
		if (sel->unit == WORDS) {
			line_len = u32slen(line->str) - 1;
			if (!DELI(l))
				for (; 0 < l        &&  !DELI(l - 1); l--);
			if (!DELI(r))
				for (; r < line_len &&  !DELI(r + 1); r++);
			r++;
		}
#undef DELI
		if (sel->unit == LINES) {
			l = 0;
			r = u32slen(line->str);
		}

		if (!sel->rect) {
			l = (i == firstline) ? l : 0;
			r = (i ==  lastline) ? r : u32slen(line->str);
		}

		while (len < u32slen(copy) + r - l + 2) {
			len += 256;
			copy = xrealloc(copy, len * sizeof(copy[0]));
		}
		cp = copy + u32slen(copy);
		wcsncpy((wchar_t *)cp, (wchar_t *)line->str + l, r - l);
		cp[r - l] = L'\0';

		if (i < lastline)
			wcscat((wchar_t *)copy, L"\n");
	}

	/* UTF8に変換して保存 */
	if (u32slen(copy)) {
		*dst = xrealloc(*dst, len * 4);
		wcstombs(*dst, (wchar_t *)copy, len * 4);
	}

	free(copy);
}
