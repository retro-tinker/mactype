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
BOOL S24Extent(HDC hdc, const WCHAR* s, int cb, UINT opt, int* newdx, SIZE* p);
BOOL S24Width(HDC hdc, UINT a, UINT b, int* w);
void S24Fallback(int error);
void S24NullGlyph(int i, int st);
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
// 試す直し方（環境変数 S24_MODE）: 0 なし / 1 GetTextExtentExPoint だけロック / 2 GetCharWidth32W も同じロック / 3 値を調べて、おかしければ 1 回だけ呼び直す
static int S24Mode()
{
	static volatile LONG m = -1;
	if (m < 0) { char b[8] = {}; GetEnvironmentVariableA("S24_MODE", b, 8); InterlockedExchange(&m, b[0] >= '0' && b[0] <= '9' ? b[0] - '0' : 0); }
	return m;
}
static SRWLOCK g_s24gdi = SRWLOCK_INIT;
static bool S24Wild(const int* v, int n)
{
	for (int i = 0; i < n; ++i) if (v[i] < 0 || v[i] > 99999 || (i && v[i] < v[i - 1])) return true;
	return false;
}
BOOL S24Width(HDC hdc, UINT a, UINT b, int* w)
{
	const bool lock = S24Mode() == 2;
	if (lock) AcquireSRWLockExclusive(&g_s24gdi);
	BOOL r = GetCharWidth32W(hdc, a, b, w);
	int w2 = 0;
	GetCharWidth32W(hdc, a, b, &w2);
	if (lock) ReleaseSRWLockExclusive(&g_s24gdi);
	if (!r || *w != w2) { InterlockedIncrement(&g_s24cnt[3]); S24Anomaly("GetCharWidth32W differs", *w, w2); }
	return r;
}
void S24Fallback(int error) { InterlockedIncrement(&g_s24cnt[2]); S24Anomaly("whole string drawn by GDI, error", 0, error); }
void S24NullGlyph(int i, int st) { InterlockedIncrement(&g_s24cnt[6]); S24Anomaly("glyph drawn by GDI, state", i, st); }

// GetTextExtentExPoint を呼んで、結果を記録する。同じ引数でもう一度呼んだ結果と比べる
BOOL S24Extent(HDC hdc, const WCHAR* s, int cb, UINT opt, int* newdx, SIZE* p)
{
	S24Rec* k = S24Get();
	const int mode = S24Mode();
	const bool lock = mode == 1 || mode == 2;
	#define S24GTE(out, size) ((opt & ETO_GLYPH_INDEX) ? GetTextExtentExPointI(hdc, (LPWORD)s, cb, 0, NULL, out, size) : GetTextExtentExPointW(hdc, s, cb, 0, NULL, out, size))
	InterlockedIncrement(&g_s24inflight);
	if (lock) AcquireSRWLockExclusive(&g_s24gdi);
	SetLastError(0); k->t0 = S24Now();
	BOOL r = S24GTE(newdx, p);
	k->gle = GetLastError(); k->t1 = S24Now();
	InterlockedIncrement(&g_s24cnt[5]);
	k->r = r; k->p = *p;
	const int n = cb < S24_MAX ? cb : S24_MAX;
	for (int i = 0; i < n; ++i) k->raw[i] = newdx[i];
	for (int i = 0; i < 8; ++i) k->text[i] = i < cb ? s[i] : 0;
	int again[S24_MAX] = {}; SIZE p2 = {}; BOOL r2 = -1;
	if (cb <= S24_MAX) r2 = S24GTE(again, &p2);
	if (lock) ReleaseSRWLockExclusive(&g_s24gdi);
	InterlockedDecrement(&g_s24inflight);
	if (!r) { InterlockedIncrement(&g_s24cnt[1]); S24Anomaly("extent returned FALSE", 0, (int)k->gle); return r; }
	int first = -1, bad = 0, prevd = 0;
	if (r2 > 0) for (int i = 0; i < n; ++i) {
		const int d = (int)((unsigned)newdx[i] - (unsigned)again[i]);   // 差が変わった所 = 幅がおかしい文字
		if (d != prevd) { if (first < 0) first = i; ++bad; }
		prevd = d;
	}
	const bool wild = S24Wild(newdx, n);
	if (wild) InterlockedIncrement(&g_s24cnt[0]);
	if (first >= 0) {
		if (!wild) InterlockedIncrement(&g_s24cnt[7]);      // おかしいが、ありえる範囲の値
		AcquireSRWLockExclusive(&g_s24lock);
		if (g_s24events < 4) {
			++g_s24events;
			S24Printf("S24 EVENT extent %s: %d char(s) with wrong width, first index %d, width %d (0x%08X) instead of %d, in flight %ld\n", wild ? "wild" : "plausible", bad, first,
				newdx[first] - (first ? newdx[first - 1] : 0), newdx[first] - (first ? newdx[first - 1] : 0), again[first] - (first ? again[first - 1] : 0), g_s24inflight);
			S24Dump1(k);
			S24Ints("raw2", again, n);
		}
		ReleaseSRWLockExclusive(&g_s24lock);
	}
	if (mode == 3 && wild) {
		r = S24GTE(newdx, p);
		if (r && S24Wild(newdx, n)) r = FALSE;
	}
	return r;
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
	S24Printf("S24 COUNT calls %ld wildExtent %ld extentFalse %ld plausibleExtent %ld badCharWidth %ld badX %ld gdiString %ld gdiGlyph %ld\n",
		g_s24cnt[5], g_s24cnt[0], g_s24cnt[1], g_s24cnt[7], g_s24cnt[3], g_s24cnt[4], g_s24cnt[2], g_s24cnt[6]);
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
