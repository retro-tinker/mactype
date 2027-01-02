// 使い捨て（test/s24-trace。マージしない）: S-24 の調査用。落ちた瞬間と、異常な値が出た瞬間の記録。
// s24-instrument.py が、ビルドの前に ft.cpp / override.cpp へ差し込む。本体のソースには入れない。
#pragma once
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>

enum { S24_MAX = 64 };
struct S24Glyph { int xBefore, dx, left, gdi32x, cx, hit, width, rows; void* glyph; unsigned short wch; };
struct S24Rec {
	LONG call;                 // このスレッドで何回目の IMPL_ExtTextOutW か
	const int* sysLpDx;        // 呼び出し側が渡した lpDx
	const int* newdx;
	const int* usedLpDx;       // 実際に使った lpDx
	int cb, glyphIndexMode;
	BOOL r; DWORD gle; SIZE p; // GetTextExtentExPointW の戻り値、エラー、大きさ
	int raw[S24_MAX];          // GDI が返したまま（差分にする前）
	int prev[S24_MAX];         // GDI を呼ぶ直前の newdx の中身
	int diff[S24_MAX];         // 差分にした後
	BOOL r2; SIZE p2; int raw2[S24_MAX];   // 異常のときだけ、同じ引数でもう一度
	unsigned short text[8];
	double t0, t1;             // GDI の呼び出しの開始と終了（ミリ秒。プロセスの最初の呼び出しから）
	int ngl; S24Glyph g[S24_MAX];
	int Dx[S24_MAX]; int xBase, px;
	int drawI, drawX, drawLeft, drawTop, drawW, drawRows, drawPitch, drawMode; void* drawBuf; void* drawGlyph;
	SIZE cache; void* pixels;
};
extern __declspec(thread) S24Rec* g_s24;
S24Rec* S24Get();
void S24Extent(HDC hdc, const WCHAR* s, int cb, UINT opt, int* newdx, BOOL r, SIZE p);
void S24Anomaly(const char* what, int i, int v);
double S24Now();
extern volatile LONG g_s24cnt[8];
extern volatile LONG g_s24inflight;

#ifdef S24_IMPL
__declspec(thread) S24Rec* g_s24 = NULL;
volatile LONG g_s24cnt[8] = {};      // 0: GDI の異常, 1: r=FALSE, 2: left, 3: gdi32x, 4: x, 5: 呼び出し回数, 6: 再試行でも異常
volatile LONG g_s24inflight = 0;     // いま GetTextExtentExPointW の中にいるスレッドの数
static SRWLOCK g_s24lock = SRWLOCK_INIT;
static char g_s24buf[65536];
static int g_s24len = 0, g_s24events = 0;
static LARGE_INTEGER g_s24t0 = {};

static void S24Printf(const char* f, ...)
{
	va_list a; va_start(a, f);
	int n = _vsnprintf_s(g_s24buf + g_s24len, sizeof(g_s24buf) - g_s24len, _TRUNCATE, f, a);
	va_end(a);
	if (n > 0) g_s24len += n;
}
double S24Now()
{
	LARGE_INTEGER t, f; QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
	if (!g_s24t0.QuadPart) g_s24t0 = t;
	return (t.QuadPart - g_s24t0.QuadPart) * 1000.0 / f.QuadPart;
}
S24Rec* S24Get()
{
	if (!g_s24) g_s24 = (S24Rec*)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(S24Rec));
	return g_s24;
}
static void S24Ints(const char* name, const int* v, int n)
{
	S24Printf("    %-5s", name);
	for (int i = 0; i < n && i < S24_MAX; ++i)
		S24Printf((v[i] < -9999 || v[i] > 99999) ? " 0x%08X" : " %d", v[i]);
	S24Printf("\n");
}
static void S24Dump1(S24Rec* k)
{
	S24Printf("    tid %lu call %ld cb %d sysLpDx %p newdx %p used %p | r %d gle %lu size %ld,%ld | t %.3f-%.3f ms\n",
		GetCurrentThreadId(), k->call, k->cb, k->sysLpDx, k->newdx, k->usedLpDx, k->r, k->gle, k->p.cx, k->p.cy, k->t0, k->t1);
	S24Ints("prev", k->prev, k->cb); S24Ints("raw", k->raw, k->cb); S24Ints("diff", k->diff, k->cb);
}
// GDI が返した配列を調べる（差分にする前に呼ぶ）
void S24Extent(HDC hdc, const WCHAR* s, int cb, UINT opt, int* newdx, BOOL r, SIZE p)
{
	S24Rec* k = S24Get();
	InterlockedIncrement(&g_s24cnt[5]);
	k->r = r; k->p = p; k->r2 = -1;
	const int n = cb < S24_MAX ? cb : S24_MAX;
	for (int i = 0; i < n; ++i) k->raw[i] = newdx[i];
	for (int i = 0; i < 8; ++i) k->text[i] = i < cb ? s[i] : 0;
	if (!r) { InterlockedIncrement(&g_s24cnt[1]); S24Anomaly("extent returned FALSE", 0, (int)k->gle); return; }
	int first = -1, bad = 0;
	for (int i = 0; i < n; ++i)
		if (newdx[i] < 0 || newdx[i] > 99999 || (i && newdx[i] < newdx[i - 1])) { if (first < 0) first = i; ++bad; }
	if (first < 0 && n == cb && newdx[cb - 1] != p.cx) InterlockedIncrement(&g_s24cnt[7]);   // 最後の値と全体の幅が合わない（数えるだけ）
	if (first < 0) return;
	InterlockedIncrement(&g_s24cnt[0]);
	int again[S24_MAX] = {}; SIZE p2 = {};
	BOOL r2 = (opt & ETO_GLYPH_INDEX) ? GetTextExtentExPointI(hdc, (LPWORD)s, n, 0, NULL, again, &p2) : GetTextExtentExPointW(hdc, s, n, 0, NULL, again, &p2);
	TEXTMETRICW tm = {}; GetTextMetricsW(hdc, &tm);
	AcquireSRWLockExclusive(&g_s24lock);
	if (g_s24events < 4) {
		++g_s24events;
		S24Printf("S24 EVENT extent: %d bad value(s), first index %d, in flight %ld, tm height %ld ave %ld first %04x last %04x\n", bad, first, g_s24inflight, tm.tmHeight, tm.tmAveCharWidth, tm.tmFirstChar, tm.tmLastChar);
		S24Dump1(k);
		S24Printf("    retry r %d size %ld,%ld\n", r2, p2.cx, p2.cy); S24Ints("raw2", again, n);
		S24Printf("    text"); for (int i = 0; i < 8; ++i) S24Printf(" %04x", k->text[i]); S24Printf("\n");
	}
	ReleaseSRWLockExclusive(&g_s24lock);
}
void S24Anomaly(const char* what, int i, int v)
{
	S24Rec* k = S24Get();
	AcquireSRWLockExclusive(&g_s24lock);
	if (g_s24events < 4) {
		++g_s24events;
		S24Printf("S24 EVENT %s: index %d value %d (0x%08X)\n", what, i, v, v);
		S24Dump1(k);
		for (int j = 0; j < k->ngl && j < S24_MAX; ++j) if (j >= i - 2 && j <= i + 1)
			S24Printf("    g[%d] wch %04x x %d dx %d left %d gdi32x %d cx %d hit %d %dx%d %p\n", j, k->g[j].wch, k->g[j].xBefore, k->g[j].dx, k->g[j].left, k->g[j].gdi32x, k->g[j].cx, k->g[j].hit, k->g[j].width, k->g[j].rows, k->g[j].glyph);
	}
	ReleaseSRWLockExclusive(&g_s24lock);
}
// t01.exe が呼ぶ。crash = 1 なら、落ちたスレッドの記録も書く（落ちたスレッドの上で呼ぶこと）
extern "C" __declspec(dllexport) const char* S24Dump(int crash)
{
	S24Printf("S24 COUNT calls %ld badExtent %ld extentFalse %ld badLeft %ld badGdi32x %ld badX %ld widthMismatch %ld\n",
		g_s24cnt[5], g_s24cnt[0], g_s24cnt[1], g_s24cnt[2], g_s24cnt[3], g_s24cnt[4], g_s24cnt[7]);
	S24Rec* k = g_s24;
	if (crash && k) {
		S24Printf("S24 CRASHREC draw i %d x %d (0x%08X) left %d top %d bitmap %dx%d pitch %d mode %d buf %p glyph %p | cache %ldx%ld pixels %p\n",
			k->drawI, k->drawX, k->drawX, k->drawLeft, k->drawTop, k->drawW, k->drawRows, k->drawPitch, k->drawMode, k->drawBuf, k->drawGlyph, k->cache.cx, k->cache.cy, k->pixels);
		S24Printf("    xBase %d px %d glyphs %d\n", k->xBase, k->px, k->ngl);
		S24Dump1(k);
		S24Ints("Dx", k->Dx, k->cb);
		for (int j = 0; j < k->ngl && j < S24_MAX; ++j)
			S24Printf("    g[%d] wch %04x x %d dx %d left %d gdi32x %d cx %d hit %d %dx%d %p\n", j, k->g[j].wch, k->g[j].xBefore, k->g[j].dx, k->g[j].left, k->g[j].gdi32x, k->g[j].cx, k->g[j].hit, k->g[j].width, k->g[j].rows, k->g[j].glyph);
	}
	return g_s24buf;
}
#endif
