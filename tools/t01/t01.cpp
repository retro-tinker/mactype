// T-01: MacType の描画結果を機械的に比べるテスト用 EXE（docs/kaizo-plan.md 4 章 段階 0）
//
// MacType.Core.dll / MacType64.Core.dll を直接 LoadLibrary し、決まった文字列を
// メモリ DC に ExtTextOutW で描いて、画素のハッシュを出す。
//
//   1. DLL を読み込む前に、同じケースを素の GDI で描いてハッシュを取る（基準）
//   2. DLL を読み込む（DllMain がフックを張る。INI は DLL と同じフォルダの MacType.ini）
//   3. 同じケースをもう一度描き、ハッシュを出す
//      - 素の GDI と同じハッシュのケースがあれば「MacType が効いていない」として失敗
//      - --repeat N: 2 回目以降（キャッシュに載った状態）も 1 回目と同じ画素かを確かめ、時間を測る
//      - --threads T: T 本のスレッドが、同じケースを同時に描く（S-01〜S-03 の確認用）。
//        落ちないことと、全スレッド・全ラウンドの画素が同じことを確かめる
//
// 出力（--out）: 1 行 1 ケース、タブ区切り
//   id  hash(MacType)  hash(GDI)  色つき画素数(MacType)  色つき画素数(GDI)
// 先頭が '#' の行は情報。比べるときは id と hash(MacType) だけを見る（run-t01.ps1）。
//
// 終了コード: 0 = 問題なし、1 = 検査に失敗、2 = 日本語フォントがない（--list-fonts）、
//             3 = DLL を読み込めない、4 = 引数の誤り、それ以外 = 例外で落ちた（例外コード）

#include <windows.h>
#include <dbghelp.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <atomic>
#include <algorithm>
#include <vector>

// ---------------------------------------------------------------- 文字列

static const wchar_t* const kTextEN  = L"The quick brown fox jumps over the lazy dog. 0123456789";
static const wchar_t* const kTextSYM = L"!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~ ©®±×÷€→←↑↓…";
static const wchar_t* const kTextJP  = L"日本語の表示テスト。ひらがな・カタカナ・漢字「全角」（括弧）１２３ＡＢＣ";

// 欧文フォント（Windows に標準で入っているもの）
static const wchar_t* const kFacesEN[] = { L"Segoe UI", L"Arial", L"Times New Roman", L"Consolas" };
// 日本語フォントの候補。MS Mincho は Default.ini の [Individual] に載っている（NormalWeight=30）
static const wchar_t* const kFacesJP[] = { L"Meiryo", L"Yu Gothic", L"MS Gothic", L"MS Mincho" };

static const int kHeights[] = { -11, -13, -16, -21, -32 };   // LOGFONT の lfHeight（文字の高さ、px）

enum TextKind { TK_EN, TK_SYM, TK_JP, TK_SWEEP };
enum DrawMode { DM_OPAQUE, DM_TRANSPARENT };
enum Variant  { V_PLAIN, V_DX, V_ZOOM, V_WIDTH };

static const wchar_t* const kTextKindName[] = { L"EN", L"SYM", L"JP", L"SWEEP" };
static const wchar_t* const kModeName[]     = { L"opaque", L"transparent" };
static const wchar_t* const kVariantName[]  = { L"plain", L"dx", L"zoom", L"width" };

struct Case {
	std::wstring id;
	std::wstring face;
	int height;
	int weight;
	bool italic;
	TextKind text;
	DrawMode mode;
	Variant variant;
	int w, h;   // 画面（DIB）の大きさ
	bool linked;   // フォント自身に文字がなく、フォントリンクなどに頼るケース（MacType が描かないこともある）
};

struct Result {
	uint64_t hash = 0;
	uint32_t colorPx = 0;   // R, G, B がそろっていない画素の数（LCD で描かれたかの目安）
	double drawMs = 0;      // 文字を描く部分だけの時間（下地の塗りとハッシュは含めない）
};

static std::wstring g_sweepText;   // 漢字を多く並べた文字列（グリフキャッシュの間引きを起こすため）
static const int kSweepPerLine = 60;

// ---------------------------------------------------------------- 小物

static double NowMs()
{
	static LARGE_INTEGER freq = {};
	if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
	LARGE_INTEGER t;
	QueryPerformanceCounter(&t);
	return (double)t.QuadPart * 1000.0 / (double)freq.QuadPart;
}

static std::string ToUtf8(const std::wstring& s)
{
	if (s.empty()) return std::string();
	int n = WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0, nullptr, nullptr);
	std::string out(n, '\0');
	WideCharToMultiByte(CP_UTF8, 0, s.c_str(), (int)s.size(), &out[0], n, nullptr, nullptr);
	return out;
}

static FILE* g_out = nullptr;   // --out のファイル

// コンソールと --out の両方に出す情報行（先頭に '#'）
static void Info(const char* fmt, ...)
{
	char buf[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	printf("# %s\n", buf);
	fflush(stdout);
	if (g_out) { fprintf(g_out, "# %s\n", buf); fflush(g_out); }
}

static void Fail(const char* fmt, ...)
{
	char buf[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	printf("FAIL: %s\n", buf);
	fflush(stdout);
	if (g_out) { fprintf(g_out, "# FAIL: %s\n", buf); fflush(g_out); }
}

static std::string Hex(uint64_t v)
{
	char b[32];
	snprintf(b, sizeof(b), "%016llx", (unsigned long long)v);
	return b;
}

// ---------------------------------------------------------------- 落ちたときの記録

static std::wstring g_symPath;   // PDB を探すフォルダ（DLL の置き場所）
static volatile LONG g_crashing = 0;
static volatile LONG g_round = -1;      // 使い捨て: 落ちたのが何周目か
static ULONGLONG g_mtStart = 0;
typedef const char* (*PFN_S24Dump)(int);
static PFN_S24Dump g_s24dump = nullptr;

// 落ちたスレッドの呼び出し履歴を、PDB があれば関数名と行番号つきで出す
static void PrintStack(const CONTEXT* ctxIn)
{
	HANDLE proc = GetCurrentProcess();
	SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_FAIL_CRITICAL_ERRORS);
	if (!SymInitializeW(proc, g_symPath.empty() ? nullptr : g_symPath.c_str(), TRUE)) {
		printf("  (SymInitialize failed: %lu)\n", GetLastError());
		return;
	}
	CONTEXT ctx = *ctxIn;
	STACKFRAME64 sf = {};
#ifdef _WIN64
	const DWORD machine = IMAGE_FILE_MACHINE_AMD64;
	sf.AddrPC.Offset = ctx.Rip; sf.AddrFrame.Offset = ctx.Rbp; sf.AddrStack.Offset = ctx.Rsp;
#else
	const DWORD machine = IMAGE_FILE_MACHINE_I386;
	sf.AddrPC.Offset = ctx.Eip; sf.AddrFrame.Offset = ctx.Ebp; sf.AddrStack.Offset = ctx.Esp;
#endif
	sf.AddrPC.Mode = sf.AddrFrame.Mode = sf.AddrStack.Mode = AddrModeFlat;
	for (int i = 0; i < 48; ++i) {
		if (!StackWalk64(machine, proc, GetCurrentThread(), &sf, &ctx, nullptr,
			SymFunctionTableAccess64, SymGetModuleBase64, nullptr) || !sf.AddrPC.Offset)
			break;
		const DWORD64 pc = sf.AddrPC.Offset;
		char modName[MAX_PATH] = "?";
		const DWORD64 base = SymGetModuleBase64(proc, pc);
		if (base) {
			char full[MAX_PATH];
			if (GetModuleFileNameA((HMODULE)(ULONG_PTR)base, full, MAX_PATH)) {
				const char* s = strrchr(full, '\\');
				lstrcpynA(modName, s ? s + 1 : full, MAX_PATH);
			}
		}
		alignas(SYMBOL_INFO) char symBuf[sizeof(SYMBOL_INFO) + 512];
		SYMBOL_INFO* sym = (SYMBOL_INFO*)symBuf;
		memset(symBuf, 0, sizeof(symBuf));
		sym->SizeOfStruct = sizeof(SYMBOL_INFO);
		sym->MaxNameLen = 511;
		DWORD64 disp = 0;
		char where[800];
		if (SymFromAddr(proc, pc, &disp, sym))
			snprintf(where, sizeof(where), "%s!%s+0x%llx", modName, sym->Name, (unsigned long long)disp);
		else
			snprintf(where, sizeof(where), "%s+0x%llx", modName, (unsigned long long)(pc - base));
		IMAGEHLP_LINE64 line = {};
		line.SizeOfStruct = sizeof(line);
		DWORD ldisp = 0;
		if (SymGetLineFromAddr64(proc, pc, &ldisp, &line)) {
			const char* f = strrchr(line.FileName, '\\');
			printf("  #%02d %s  (%s:%lu)\n", i, where, f ? f + 1 : line.FileName, line.LineNumber);
		} else {
			printf("  #%02d %s\n", i, where);
		}
	}
	fflush(stdout);
}

static LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep)
{
	// 複数のスレッドが同時に落ちたら、最初の 1 本だけ記録する
	if (InterlockedCompareExchange(&g_crashing, 1, 0) != 0) {
		Sleep(INFINITE);
	}
	const EXCEPTION_RECORD* er = ep->ExceptionRecord;
	wchar_t mod[MAX_PATH] = L"?";
	HMODULE hm = nullptr;
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
		(LPCWSTR)er->ExceptionAddress, &hm) && hm) {
		GetModuleFileNameW(hm, mod, MAX_PATH);
	}
	printf("CRASH: exception 0x%08lx at %p (module %s + 0x%llx), thread %lu\n",
		(unsigned long)er->ExceptionCode, er->ExceptionAddress, ToUtf8(mod).c_str(),
		(unsigned long long)((const char*)er->ExceptionAddress - (const char*)hm), GetCurrentThreadId());
	if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2)
		printf("  access violation: %s address %p\n",
			er->ExceptionInformation[0] == 0 ? "read" : (er->ExceptionInformation[0] == 1 ? "write" : "execute"),
			(void*)er->ExceptionInformation[1]);
	{	// 使い捨て: レジスタと、落ちた場所
		const CONTEXT* c = ep->ContextRecord;
		printf("  round %ld, %llu ms after the threads started\n", g_round, GetTickCount64() - g_mtStart);
#ifdef _WIN64
		printf("  REG rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n  REG rsi=%016llx rdi=%016llx rbp=%016llx rsp=%016llx\n  REG r8=%016llx r9=%016llx r10=%016llx r11=%016llx\n  REG r12=%016llx r13=%016llx r14=%016llx r15=%016llx\n",
			c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->Rbp, c->Rsp, c->R8, c->R9, c->R10, c->R11, c->R12, c->R13, c->R14, c->R15);
		const ULONG_PTR sp = c->Rsp;
#else
		printf("  REG eax=%08lx ebx=%08lx ecx=%08lx edx=%08lx esi=%08lx edi=%08lx ebp=%08lx esp=%08lx\n",
			c->Eax, c->Ebx, c->Ecx, c->Edx, c->Esi, c->Edi, c->Ebp, c->Esp);
		const ULONG_PTR sp = c->Esp;
#endif
		for (int i = 0; i < 40; i += 4) {
			const ULONG_PTR* q = (const ULONG_PTR*)sp + i;
			printf("  STK +%03x %p %p %p %p\n", (unsigned)(i * sizeof(void*)), (void*)q[0], (void*)q[1], (void*)q[2], (void*)q[3]);
		}
	}
	fflush(stdout);
	if (g_s24dump) { fputs(g_s24dump(1), stdout); fflush(stdout); }
	PrintStack(ep->ContextRecord);
	if (g_out) {
		fprintf(g_out, "# CRASH: exception 0x%08lx module %s\n", (unsigned long)er->ExceptionCode, ToUtf8(mod).c_str());
		fflush(g_out);
	}
	TerminateProcess(GetCurrentProcess(), er->ExceptionCode);
	return EXCEPTION_EXECUTE_HANDLER;
}

// ヒープ破壊（0xC0000374）は、SetUnhandledExceptionFilter の関数を通らずにプロセスが終わる。
// ベクター例外ハンドラで先に拾って、検出した場所の呼び出し履歴を出す。
// 出るのは「壊れているのに気づいた場所」で、「壊した場所」とは限らない
static LONG WINAPI HeapCorruptionVeh(EXCEPTION_POINTERS* ep)
{
	if (ep->ExceptionRecord->ExceptionCode == 0xC0000374) {
		printf("# heap corruption detected (the stack below is where it was noticed, not always where it was caused)\n");
		return CrashFilter(ep);
	}
	return EXCEPTION_CONTINUE_SEARCH;
}

// ---------------------------------------------------------------- フォントの有無

static int CALLBACK EnumFaceProc(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp)
{
	*(bool*)lp = true;
	return 0;
}

static bool FaceExists(const std::wstring& face)
{
	HDC dc = GetDC(nullptr);
	LOGFONTW lf = {};
	lf.lfCharSet = DEFAULT_CHARSET;
	lstrcpynW(lf.lfFaceName, face.c_str(), LF_FACESIZE);
	bool found = false;
	EnumFontFamiliesExW(dc, &lf, EnumFaceProc, (LPARAM)&found, 0);
	ReleaseDC(nullptr, dc);
	return found;
}

// そのフォント自身が、文字列の全文字を持っているか（フォントリンクに頼らず描けるか）
static bool FaceCovers(const std::wstring& face, const std::wstring& text, int* missing = nullptr)
{
	HDC dc = CreateCompatibleDC(nullptr);
	LOGFONTW lf = {};
	lf.lfHeight = -16;
	lf.lfCharSet = DEFAULT_CHARSET;
	lstrcpynW(lf.lfFaceName, face.c_str(), LF_FACESIZE);
	HFONT f = CreateFontIndirectW(&lf);
	HGDIOBJ old = SelectObject(dc, f);
	std::vector<WORD> idx(text.size());
	int miss = -1;
	if (GetGlyphIndicesW(dc, text.c_str(), (int)text.size(), idx.data(), GGI_MARK_NONEXISTING_GLYPHS) != GDI_ERROR) {
		miss = 0;
		for (WORD w : idx) if (w == 0xFFFF) ++miss;
	}
	SelectObject(dc, old);
	DeleteObject(f);
	DeleteDC(dc);
	if (missing) *missing = miss;
	return miss == 0;
}

// レジストリの SystemLink（フォントリンク先の一覧）。FontLink=2 の MacType はこれを読む
static std::string SystemLinkInfo(const std::wstring& face)
{
	HKEY key;
	if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\FontLink\\SystemLink",
		0, KEY_READ, &key) != ERROR_SUCCESS)
		return "no SystemLink key";
	DWORD type = 0, size = 0;
	std::string out = "no SystemLink entry";
	if (RegQueryValueExW(key, face.c_str(), nullptr, &type, nullptr, &size) == ERROR_SUCCESS && type == REG_MULTI_SZ) {
		std::vector<wchar_t> buf(size / sizeof(wchar_t) + 2, 0);
		if (RegQueryValueExW(key, face.c_str(), nullptr, &type, (LPBYTE)buf.data(), &size) == ERROR_SUCCESS) {
			int n = 0;
			std::wstring first;
			for (const wchar_t* p = buf.data(); *p; p += lstrlenW(p) + 1) { if (!n) first = p; ++n; }
			out = "SystemLink " + std::to_string(n) + " entries, first: " + ToUtf8(first);
		}
	}
	RegCloseKey(key);
	return out;
}

// U+4E00 から順に、フォントが持っている漢字を count 個集める
static std::wstring CollectKanji(const std::wstring& face, size_t count)
{
	HDC dc = CreateCompatibleDC(nullptr);
	LOGFONTW lf = {};
	lf.lfHeight = -16;
	lf.lfCharSet = DEFAULT_CHARSET;
	lstrcpynW(lf.lfFaceName, face.c_str(), LF_FACESIZE);
	HFONT f = CreateFontIndirectW(&lf);
	HGDIOBJ old = SelectObject(dc, f);
	std::wstring out;
	wchar_t chunk[256];
	WORD idx[256];
	for (wchar_t base = 0x4E00; base < 0x9F00 && out.size() < count; base += 256) {
		for (int i = 0; i < 256; ++i) chunk[i] = (wchar_t)(base + i);
		if (GetGlyphIndicesW(dc, chunk, 256, idx, GGI_MARK_NONEXISTING_GLYPHS) == GDI_ERROR) break;
		for (int i = 0; i < 256 && out.size() < count; ++i)
			if (idx[i] != 0xFFFF) out.push_back(chunk[i]);
	}
	SelectObject(dc, old);
	DeleteObject(f);
	DeleteDC(dc);
	return out;
}

// ---------------------------------------------------------------- 描画

struct Canvas {
	HDC dc = nullptr;
	HBITMAP bmp = nullptr;
	HGDIOBJ old = nullptr;
	uint32_t* bits = nullptr;
	int w = 0, h = 0;

	bool Create(int width, int height)
	{
		w = width; h = height;
		dc = CreateCompatibleDC(nullptr);
		if (!dc) return false;
		BITMAPINFO bi = {};
		bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
		bi.bmiHeader.biWidth = w;
		bi.bmiHeader.biHeight = -h;   // 上から下
		bi.bmiHeader.biPlanes = 1;
		bi.bmiHeader.biBitCount = 32;   // 16bpp 以下だと MacType は描かない（override.cpp の ETOE_MONO）
		bi.bmiHeader.biCompression = BI_RGB;
		void* p = nullptr;
		bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
		if (!bmp) return false;
		bits = (uint32_t*)p;
		old = SelectObject(dc, bmp);
		return true;
	}
	void Destroy()
	{
		if (dc) { SelectObject(dc, old); DeleteDC(dc); }
		if (bmp) DeleteObject(bmp);
		dc = nullptr; bmp = nullptr; bits = nullptr;
	}
};

static void FillBackground(Canvas& c, DrawMode mode)
{
	GdiFlush();
	if (mode == DM_OPAQUE) {
		for (int i = 0, n = c.w * c.h; i < n; ++i) c.bits[i] = 0x00FFFFFF;
		return;
	}
	// 透明描画の下地: 決まった模様（MacType は描画先から背景を写し取って合成する）
	for (int y = 0; y < c.h; ++y) {
		uint32_t* row = c.bits + (size_t)y * c.w;
		for (int x = 0; x < c.w; ++x) {
			uint32_t r = (uint32_t)(x * 255 / (c.w - 1));
			uint32_t g = (uint32_t)(y * 255 / (c.h - 1));
			uint32_t b = (uint32_t)(((x / 7) ^ (y / 5)) & 1 ? 0xC0 : 0x40);
			row[x] = (r << 16) | (g << 8) | b;
		}
	}
}

static Result HashCanvas(Canvas& c)
{
	GdiFlush();
	// FNV-1a 64bit。BGRA の 4 バイトすべてを入れる（αだけ変わる変更も見逃さない）
	uint64_t h = 0xcbf29ce484222325ULL;
	const uint8_t* p = (const uint8_t*)c.bits;
	const size_t n = (size_t)c.w * c.h * 4;
	for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 0x100000001b3ULL; }
	h ^= (uint64_t)c.w << 32 | (uint32_t)c.h; h *= 0x100000001b3ULL;
	Result r;
	r.hash = h;
	for (size_t i = 0, m = (size_t)c.w * c.h; i < m; ++i) {
		uint32_t v = c.bits[i];
		uint32_t b = v & 0xFF, g = (v >> 8) & 0xFF, rr = (v >> 16) & 0xFF;
		if (b != g || g != rr) ++r.colorPx;
	}
	return r;
}

static const wchar_t* CaseText(const Case& k, int* len)
{
	const wchar_t* s = nullptr;
	switch (k.text) {
	case TK_EN:    s = kTextEN; break;
	case TK_SYM:   s = kTextSYM; break;
	case TK_JP:    s = kTextJP; break;
	case TK_SWEEP: *len = (int)g_sweepText.size(); return g_sweepText.c_str();
	}
	*len = lstrlenW(s);
	return s;
}

static Result DrawCase(const Case& k, Canvas& c)
{
	FillBackground(c, k.mode);
	const double t0 = NowMs();

	LOGFONTW lf = {};
	lf.lfHeight = k.height;
	lf.lfWidth = (k.variant == V_WIDTH) ? (-k.height) / 3 : 0;
	lf.lfWeight = k.weight;
	lf.lfItalic = k.italic ? TRUE : FALSE;
	lf.lfCharSet = DEFAULT_CHARSET;
	lf.lfOutPrecision = OUT_DEFAULT_PRECIS;
	lf.lfClipPrecision = CLIP_DEFAULT_PRECIS;
	lf.lfQuality = DEFAULT_QUALITY;
	lf.lfPitchAndFamily = DEFAULT_PITCH | FF_DONTCARE;
	lstrcpynW(lf.lfFaceName, k.face.c_str(), LF_FACESIZE);
	HFONT font = CreateFontIndirectW(&lf);
	HGDIOBJ oldFont = SelectObject(c.dc, font);
	SetTextAlign(c.dc, TA_LEFT | TA_TOP | TA_NOUPDATECP);

	UINT opts = 0;
	RECT rc = { 4, 4, c.w - 4, c.h - 4 };
	if (k.mode == DM_OPAQUE) {
		SetBkMode(c.dc, OPAQUE);
		SetBkColor(c.dc, RGB(255, 255, 255));
		SetTextColor(c.dc, RGB(0, 0, 0));
		opts = ETO_OPAQUE;
	} else {
		SetBkMode(c.dc, TRANSPARENT);
		SetTextColor(c.dc, RGB(20, 40, 160));
	}

	if (k.variant == V_ZOOM) {
		SetGraphicsMode(c.dc, GM_ADVANCED);
		XFORM xf = { 1.25f, 0, 0, 1.25f, 0, 0 };   // 拡大だけ（MacType は拡大縮小だけ自分で描く）
		SetWorldTransform(c.dc, &xf);
	}

	int len = 0;
	const wchar_t* s = CaseText(k, &len);
	const int x = 8, y = 6;
	if (k.text == TK_SWEEP) {
		const int lineH = -k.height + 6;
		for (int i = 0, line = 0; i < len; i += kSweepPerLine, ++line) {
			int n = (len - i < kSweepPerLine) ? (len - i) : kSweepPerLine;
			ExtTextOutW(c.dc, x, y + line * lineH, opts, (opts & ETO_OPAQUE) ? &rc : nullptr, s + i, (UINT)n, nullptr);
			opts &= ~ETO_OPAQUE;   // 塗りつぶしは最初の 1 回だけ
		}
	} else if (k.variant == V_DX) {
		// アプリが文字ごとの送り幅を渡す場合（Word などはこちら）。GDI の幅に 1px ずつ足す
		std::vector<int> dx(len);
		SIZE sz = {};
		if (GetTextExtentExPointW(c.dc, s, len, 0, nullptr, dx.data(), &sz)) {
			for (int i = len - 1; i > 0; --i) dx[i] -= dx[i - 1];
			for (int i = 0; i < len; ++i) dx[i] += 1;
			ExtTextOutW(c.dc, x, y, opts, &rc, s, (UINT)len, dx.data());
		}
	} else {
		ExtTextOutW(c.dc, x, y, opts, (opts & ETO_OPAQUE) ? &rc : nullptr, s, (UINT)len, nullptr);
	}

	if (k.variant == V_ZOOM) {
		ModifyWorldTransform(c.dc, nullptr, MWT_IDENTITY);
		SetGraphicsMode(c.dc, GM_COMPATIBLE);
	}
	SelectObject(c.dc, oldFont);
	DeleteObject(font);
	GdiFlush();
	const double t1 = NowMs();
	Result r = HashCanvas(c);
	r.drawMs = t1 - t0;
	return r;
}

// ケースごとに使う DIB（大きさ別に 1 枚ずつ、スレッドごと）
struct CanvasSet {
	std::vector<Canvas> list;
	Canvas* Get(int w, int h)
	{
		for (auto& c : list) if (c.w == w && c.h == h) return &c;
		list.emplace_back();
		if (!list.back().Create(w, h)) {
			printf("FAIL: CreateDIBSection %dx%d\n", w, h);
			fflush(stdout);
			ExitProcess(1);
		}
		return &list.back();
	}
	~CanvasSet() { for (auto& c : list) c.Destroy(); }
};

// ---------------------------------------------------------------- ケース一覧

static std::wstring MakeId(const std::wstring& face, int height, int weight, bool italic, TextKind t, DrawMode m, Variant v)
{
	wchar_t b[256];
	const wchar_t* style = (weight >= FW_BOLD) ? (italic ? L"BI" : L"B") : (italic ? L"I" : L"R");
	swprintf(b, 256, L"%ls|h%d|%ls|%ls|%ls|%ls", face.c_str(), -height, style, kTextKindName[t], kModeName[m], kVariantName[v]);
	return b;
}

static void AddCase(std::vector<Case>& cases, const std::wstring& face, int height, int weight, bool italic,
	TextKind t, DrawMode m, Variant v)
{
	Case k;
	k.face = face; k.height = height; k.weight = weight; k.italic = italic;
	k.text = t; k.mode = m; k.variant = v;
	if (t == TK_SWEEP) {
		int lines = (int)((g_sweepText.size() + kSweepPerLine - 1) / kSweepPerLine);
		k.w = kSweepPerLine * (-height) + 40;
		k.h = lines * (-height + 6) + 20;
	} else {
		k.w = 1400;
		k.h = 2 * (-height) + 24;
	}
	k.id = MakeId(face, height, weight, italic, t, m, v);
	int len = 0;
	const wchar_t* s = CaseText(k, &len);
	k.linked = !FaceCovers(face, std::wstring(s, len));
	cases.push_back(k);
}

static std::vector<Case> BuildCases(const std::vector<std::wstring>& facesEN, const std::vector<std::wstring>& facesJP,
	const std::wstring& sweepFace)
{
	std::vector<Case> cases;
	struct Style { int weight; bool italic; };
	const Style styles[] = { { FW_NORMAL, false }, { FW_BOLD, false }, { FW_NORMAL, true } };
	std::vector<std::wstring> faces = facesEN;
	faces.insert(faces.end(), facesJP.begin(), facesJP.end());
	// 基本: フォント × 太さ・斜体 × 大きさ × 文字列 × 背景（欧文フォントの日本語はフォントリンク経由）
	for (const auto& f : faces)
		for (const auto& st : styles)
			for (int h : kHeights)
				for (int t = TK_EN; t <= TK_JP; ++t)
					for (int m = DM_OPAQUE; m <= DM_TRANSPARENT; ++m)
						AddCase(cases, f, h, st.weight, st.italic, (TextKind)t, (DrawMode)m, V_PLAIN);
	// 描き方の違い: 送り幅つき、拡大した DC、幅を指定したフォント
	std::vector<std::wstring> vf;
	if (!facesEN.empty()) vf.push_back(facesEN[0]);
	if (!facesJP.empty()) vf.push_back(facesJP[0]);
	for (const auto& f : vf)
		for (int v = V_DX; v <= V_WIDTH; ++v)
			for (int t : { TK_EN, TK_JP })
				AddCase(cases, f, -16, FW_NORMAL, false, (TextKind)t, DM_OPAQUE, (Variant)v);
	// 漢字を多く描いて、グリフキャッシュの間引き（2048 個追加ごと）を起こす
	if (!sweepFace.empty() && !g_sweepText.empty())
		AddCase(cases, sweepFace, -16, FW_NORMAL, false, TK_SWEEP, DM_OPAQUE, V_PLAIN);
	return cases;
}

// ---------------------------------------------------------------- フックの確認（情報として出す）

// インポート用の小さな飛び先（jmp [addr]）なら、その先を返す。Detours も同じように辿って本体をフックする
static const uint8_t* FollowJmpStub(const uint8_t* p)
{
	for (int i = 0; i < 4 && p; ++i) {
#ifdef _WIN64
		if (p[0] == 0x48 && p[1] == 0xFF && p[2] == 0x25) ++p;   // rex.w jmp
		if (p[0] == 0xFF && p[1] == 0x25) {
			int32_t d = *(const int32_t*)(p + 2);
			p = *(const uint8_t* const*)(p + 6 + d);
			continue;
		}
#else
		if (p[0] == 0xFF && p[1] == 0x25) {
			p = **(const uint8_t* const* const*)(p + 2);
			continue;
		}
#endif
		break;
	}
	return p;
}

static std::string Bytes(const uint8_t* p, int n)
{
	std::string s;
	char b[4];
	for (int i = 0; i < n; ++i) { snprintf(b, sizeof(b), "%02x", p[i]); s += b; }
	return s;
}

// MacType の IsRunAsUser（hook.cpp）と同じ判定。false だと DirectWrite のフックは張られない
static bool IsRunAsUserLikeMacType()
{
	HANDLE tok = nullptr;
	if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
	DWORD len = 0;
	GetTokenInformation(tok, TokenGroups, nullptr, 0, &len);
	std::vector<uint8_t> buf(len ? len : 1);
	bool ret = false;
	if (GetTokenInformation(tok, TokenGroups, buf.data(), len, &len)) {
		SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
		PSID inter = nullptr, svc = nullptr;
		AllocateAndInitializeSid(&nt, 1, SECURITY_INTERACTIVE_RID, 0, 0, 0, 0, 0, 0, 0, &inter);
		AllocateAndInitializeSid(&nt, 1, SECURITY_SERVICE_RID, 0, 0, 0, 0, 0, 0, 0, &svc);
		const TOKEN_GROUPS* g = (const TOKEN_GROUPS*)buf.data();
		for (DWORD i = 0; i < g->GroupCount; ++i) {
			if (inter && EqualSid(g->Groups[i].Sid, inter)) { ret = true; break; }
			if (svc && EqualSid(g->Groups[i].Sid, svc)) { ret = false; break; }
		}
		if (inter) FreeSid(inter);
		if (svc) FreeSid(svc);
	}
	CloseHandle(tok);
	return ret;
}

// ---------------------------------------------------------------- 複数スレッド用の待ち合わせ

class Barrier {
public:
	explicit Barrier(int n) : n_(n), left_(n) {}
	void Wait()
	{
		std::unique_lock<std::mutex> lk(m_);
		const unsigned gen = gen_;
		if (--left_ == 0) { left_ = n_; ++gen_; cv_.notify_all(); return; }
		cv_.wait(lk, [&] { return gen != gen_; });
	}
private:
	std::mutex m_;
	std::condition_variable cv_;
	const int n_;
	int left_;
	unsigned gen_ = 0;
};

// ---------------------------------------------------------------- main

static void Usage()
{
	printf(
		"usage: t01.exe --dll <MacType(64).Core.dll> [options]\n"
		"       t01.exe --list-fonts [--add-font <file>]... [--jp-face <name>]...\n"
		"  --out <file>        結果を書き出す（UTF-8、タブ区切り）\n"
		"  --repeat <N>        単スレッドで全ケースを N 回描く（既定 1）。2 回目以降も同じ画素か確かめ、時間を出す\n"
		"  --threads <T>       T 本のスレッドで、同じケースを同時に描く（S-01〜S-03 の確認）\n"
		"  --rounds <R>        --threads のとき、全ケースを何周するか（既定 3）\n"
		"  --add-font <file>   AddFontResourceEx(FR_PRIVATE) でフォントを読み込む（日本語フォントがないとき用）\n"
		"  --jp-face <name>    日本語フォントの候補に足す（--add-font で読んだフォントの名前など）\n"
		"  --no-gdi-check      素の GDI と画素が違うかの確認を省く（速度だけ見たいとき）\n");
}

// 使い捨て: S-24 b の 4 つの道を確実に通す。Core DLL が呼ぶ GetTextExtentExPointW / I を差し替えて、わざとおかしい幅を返す
static int g_injMode = 0, g_injCalls = 0;
static int InjBad(int mode, int call) {
	// 1: 1 回目だけおかしい / 2: 2 回とも、別の値 / 3: 2 回とも同じ 40000 / 4: 1 回目がおかしく、2 回目は失敗
	if (mode == 3) return 40000;
	if (call == 1) return -1358967037;
	return mode == 2 ? 0x2EC1F161 : 0;
}
static BOOL InjApply(BOOL ok, int n, LPINT dx) {
	const int call = ++g_injCalls;
	if (!ok || !dx || !g_injMode) return ok;
	if (g_injMode == 4 && call > 1) return FALSE;
	const int bad = InjBad(g_injMode, call);
	if (bad) for (int i = n > 3 ? 3 : n - 1, d = bad - 16; i < n; ++i) dx[i] = (int)((unsigned)dx[i] + (unsigned)d);
	return ok;
}
static BOOL WINAPI InjW(HDC h, LPCWSTR s, int n, int m, LPINT f, LPINT dx, LPSIZE z) { return InjApply(GetTextExtentExPointW(h, s, n, m, f, dx, z), n, dx); }
static BOOL WINAPI InjI(HDC h, LPWORD s, int n, int m, LPINT f, LPINT dx, LPSIZE z) { return InjApply(GetTextExtentExPointI(h, s, n, m, f, dx, z), n, dx); }
static int PatchIat(HMODULE m, const char* name, void* fn) {
	BYTE* b = (BYTE*)m; int hits = 0;
	auto* nt = (IMAGE_NT_HEADERS*)(b + ((IMAGE_DOS_HEADER*)b)->e_lfanew);
	auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	for (auto* d = (IMAGE_IMPORT_DESCRIPTOR*)(b + dir.VirtualAddress); d->Name; ++d) {
		auto* o = (IMAGE_THUNK_DATA*)(b + d->OriginalFirstThunk); auto* t = (IMAGE_THUNK_DATA*)(b + d->FirstThunk);
		for (; o->u1.AddressOfData; ++o, ++t) {
			if (IMAGE_SNAP_BY_ORDINAL(o->u1.Ordinal)) continue;
			if (strcmp((char*)((IMAGE_IMPORT_BY_NAME*)(b + o->u1.AddressOfData))->Name, name)) continue;
			DWORD old; VirtualProtect(&t->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
			t->u1.Function = (ULONG_PTR)fn; VirtualProtect(&t->u1.Function, sizeof(void*), old, &old); ++hits;
		}
	}
	return hits;
}

int wmain(int argc, wchar_t** argv)
{
	SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
	SetUnhandledExceptionFilter(CrashFilter);
	AddVectoredExceptionHandler(1, HeapCorruptionVeh);

	std::wstring dllPath, outPath;
	std::vector<std::wstring> addFonts, extraJP;
	int repeat = 1, threads = 0, rounds = 3;
	bool listFonts = false, gdiCheck = true;
	std::wstring speed;   // 使い捨て（test/p05-speed）: same / spread / mixed
	for (int i = 1; i < argc; ++i) {
		std::wstring a = argv[i];
		auto next = [&]() -> std::wstring { if (i + 1 >= argc) { Usage(); exit(4); } return argv[++i]; };
		if (a == L"--dll") dllPath = next();
		else if (a == L"--out") outPath = next();
		else if (a == L"--repeat") repeat = _wtoi(next().c_str());
		else if (a == L"--threads") threads = _wtoi(next().c_str());
		else if (a == L"--rounds") rounds = _wtoi(next().c_str());
		else if (a == L"--add-font") addFonts.push_back(next());
		else if (a == L"--speed") speed = next();
		else if (a == L"--jp-face") extraJP.push_back(next());
		else if (a == L"--list-fonts") listFonts = true;
		else if (a == L"--no-gdi-check") gdiCheck = false;
		else { Usage(); return 4; }
	}
	if ((!listFonts && dllPath.empty()) || repeat < 1 || threads < 0 || rounds < 1) { Usage(); return 4; }

	if (!outPath.empty()) {
		g_out = _wfopen(outPath.c_str(), L"wb");
		if (!g_out) { printf("FAIL: cannot open %s\n", ToUtf8(outPath).c_str()); return 4; }
	}

	Info("T-01 render check (%s)", sizeof(void*) == 8 ? "x64" : "Win32");
	{
		typedef LONG(WINAPI* PFN_RtlGetVersion)(OSVERSIONINFOW*);
		OSVERSIONINFOW vi = { sizeof(vi) };
		auto p = (PFN_RtlGetVersion)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion");
		if (p) p(&vi);
		Info("os %lu.%lu.%lu, ACP %u, logical CPUs %u", vi.dwMajorVersion, vi.dwMinorVersion, vi.dwBuildNumber,
			GetACP(), std::thread::hardware_concurrency());
	}

	// ---- フォントの準備（DLL を読む前に）
	for (const auto& f : addFonts) {
		int n = AddFontResourceExW(f.c_str(), FR_PRIVATE, nullptr);
		Info("AddFontResourceEx %s -> %d", ToUtf8(f).c_str(), n);
		if (!n) { Fail("could not add font %s", ToUtf8(f).c_str()); return 1; }
	}
	std::vector<std::wstring> facesEN, facesJP;
	for (auto f : kFacesEN) {
		bool ok = FaceExists(f);
		Info("font %-16s %s; %s", ToUtf8(f).c_str(), ok ? "found" : "missing", SystemLinkInfo(f).c_str());
		if (ok) facesEN.push_back(f);
	}
	std::vector<std::wstring> jpCandidates(std::begin(kFacesJP), std::end(kFacesJP));
	jpCandidates.insert(jpCandidates.end(), extraJP.begin(), extraJP.end());
	for (const auto& f : jpCandidates) {
		bool ok = FaceExists(f);
		int miss = -1;
		if (ok) ok = FaceCovers(f, kTextJP, &miss);
		Info("font %-16s %s", ToUtf8(f).c_str(), ok ? "found, covers JP text" :
			(miss > 0 ? "found, but lacks some JP glyphs (not used)" : "missing"));
		if (ok) facesJP.push_back(f);
	}
	if (listFonts) return facesJP.empty() ? 2 : 0;
	if (facesJP.empty()) {
		Fail("no Japanese font. Use --add-font <file> --jp-face <name>");
		return 2;
	}
	if (facesEN.empty()) { Fail("no Latin font found"); return 1; }

	// 間引きを起こすための漢字（2048 を超える数）。一番多く持っている日本語フォントで描く
	std::wstring sweepFace;
	for (const auto& f : facesJP) {
		std::wstring s = CollectKanji(f, 2400);
		if (s.size() > g_sweepText.size()) { g_sweepText = s; sweepFace = f; }
	}
	Info("sweep: %u kanji with %s%s", (unsigned)g_sweepText.size(), ToUtf8(sweepFace).c_str(),
		g_sweepText.size() > 2048 ? "" : " (fewer than 2048: cache compaction may not happen)");

	const std::vector<Case> cases = BuildCases(facesEN, facesJP, sweepFace);
	Info("cases: %u", (unsigned)cases.size());

	// ---- フックの確認用に、読み込む前の状態を取っておく
	const uint8_t* etoExport = (const uint8_t*)GetProcAddress(GetModuleHandleW(L"gdi32.dll"), "ExtTextOutW");
	const uint8_t* etoBody = FollowJmpStub(etoExport);
	uint8_t etoBefore[16];
	memcpy(etoBefore, etoBody, sizeof(etoBefore));
	const bool dwBefore = GetModuleHandleW(L"dwrite.dll") != nullptr;
	const bool d2dBefore = GetModuleHandleW(L"d2d1.dll") != nullptr;

	// ---- 素の GDI で描く（基準）
	std::vector<Result> gdi(cases.size());
	if (gdiCheck) {
		CanvasSet cs;
		const double t0 = NowMs();
		for (size_t i = 0; i < cases.size(); ++i)
			gdi[i] = DrawCase(cases[i], *cs.Get(cases[i].w, cases[i].h));
		Info("gdi pass: %.1f ms", NowMs() - t0);
	}

	// ---- MacType を読み込む
	{
		WIN32_FILE_ATTRIBUTE_DATA fa = {};
		GetFileAttributesExW(dllPath.c_str(), GetFileExInfoStandard, &fa);
		Info("dll %s (%lu bytes)", ToUtf8(dllPath).c_str(), fa.nFileSizeLow);
	}
	const double tl0 = NowMs();
	if (speed.rfind(L"gdi", 0) == 0) {
		// 使い捨て（test/s24-trace）: MacType なしで、8 スレッドが同時に GDI に文字幅を聞く。MacType と同じ呼び方。
		// gdiext: GetTextExtentExPointW だけ / gdimix: 続けて 1 文字ずつ GetCharWidth32W も呼ぶ
		// gdiextlock: GetTextExtentExPointW をロック / gdimixlock1: 同じく、GetCharWidth32W は素のまま / gdimixlock2: 両方を同じロックで囲む
		const Case& k = cases.back();
		Barrier bar(threads);
		SRWLOCK lk = SRWLOCK_INIT;
		const bool mix = speed.rfind(L"gdimix", 0) == 0;
		// gdiapp: 半分のスレッドはロックつきの GetTextExtentExPointW、残りはアプリ役でロックなしの GetTextExtentPoint32W
		const bool app = speed == L"gdiapp";
		const bool lockExt = app || speed.find(L"lock") != std::wstring::npos, lockCw = speed == L"gdimixlock2";
		std::vector<std::vector<LONG>> appCx(threads);
		const int nLines = (int)((g_sweepText.size() + kSweepPerLine - 1) / kSweepPerLine);
		struct Got { int n; BOOL ok; int v[64]; int w[64]; int re; };   // re: 0 測り直さない / 1 正常になった / 2 同じ値 / 3 2 回目もおかしい
		auto isWild = [](const int* v, int n) { for (int q = 0; q < n; ++q) { const long long a = (long long)v[q] - (q ? v[q - 1] : 0); if (a > 0x7FFF || a < -0x7FFF) return true; } return false; };
		std::vector<std::vector<Got>> got(threads, std::vector<Got>(nLines * rounds));
		auto measure = [&](HDC dc, int line, Got& g, bool useLock) {
			const size_t i = (size_t)line * kSweepPerLine;
			g.n = (int)std::min<size_t>(kSweepPerLine, g_sweepText.size() - i);
			for (int q = 0; q < 64; ++q) { g.v[q] = 0x2BB00000 | q; g.w[q] = -1; }
			SIZE p = {};
			if (useLock && lockExt) AcquireSRWLockExclusive(&lk);
			g.ok = GetTextExtentExPointW(dc, g_sweepText.c_str() + i, g.n, 0, nullptr, g.v, &p);
			g.re = 0;
			if (app && g.ok && isWild(g.v, g.n)) {
				int again[64] = {};
				const BOOL ok2 = GetTextExtentExPointW(dc, g_sweepText.c_str() + i, g.n, 0, nullptr, again, &p);
				if (!ok2) g.re = 3;
				else if (isWild(again, g.n)) g.re = memcmp(again, g.v, g.n * sizeof(int)) ? 3 : 2;
				else g.re = 1;
				if (g.re == 1) memcpy(g.v, again, g.n * sizeof(int));
			}
			if (useLock && lockExt) ReleaseSRWLockExclusive(&lk);
			if (mix) for (int q = 0; q < g.n; ++q) {
				if (useLock && lockCw) AcquireSRWLockExclusive(&lk);
				GetCharWidth32W(dc, g_sweepText[i + q], g_sweepText[i + q], &g.w[q]);
				if (useLock && lockCw) ReleaseSRWLockExclusive(&lk);
			}
		};
		auto font = [&]() {
			LOGFONTW lf = {};
			lf.lfHeight = k.height; lf.lfWeight = k.weight; lf.lfCharSet = DEFAULT_CHARSET;
			lstrcpynW(lf.lfFaceName, k.face.c_str(), LF_FACESIZE);
			return CreateFontIndirectW(&lf);
		};
		auto worker = [&](int t) {
			Canvas c;
			if (!c.Create(k.w, k.h)) return;
			bar.Wait();
			for (int rd = 0; rd < rounds; ++rd) {
				HFONT f = font();
				HGDIOBJ of = SelectObject(c.dc, f);
				for (int l = 0; l < nLines; ++l) {
					if (app && t >= threads / 2) {
						SIZE sz = {};
						const size_t i0 = (size_t)l * kSweepPerLine;
						GetTextExtentPoint32W(c.dc, g_sweepText.c_str() + i0, (int)std::min<size_t>(kSweepPerLine, g_sweepText.size() - i0), &sz);
						appCx[t].push_back(sz.cx);
						got[t][rd * nLines + l].n = 0; got[t][rd * nLines + l].ok = TRUE;
					} else measure(c.dc, l, got[t][rd * nLines + l], true);
				}
				SelectObject(c.dc, of); DeleteObject(f);
			}
			c.Destroy();
		};
		std::vector<std::thread> ths;
		for (int t = 0; t < threads; ++t) ths.emplace_back(worker, t);
		for (auto& th : ths) th.join();
		// 1 本になってから測ったものを正解にする
		std::vector<Got> ref(nLines);
		{
			Canvas c; c.Create(k.w, k.h);
			HFONT f = font(); HGDIOBJ of = SelectObject(c.dc, f);
			for (int l = 0; l < nLines; ++l) measure(c.dc, l, ref[l], false);
			SelectObject(c.dc, of); DeleteObject(f); c.Destroy();
		}
		int calls = 0, wild = 0, plausible = 0, fals = 0, cwCalls = 0, cwBad = 0, shown = 0, late = 0;
		for (int t = 0; t < threads; ++t) for (int x = 0; x < nLines * rounds; ++x) {
			const Got& g = got[t][x]; const Got& e = ref[x % nLines];
			++calls;
			if (!g.ok) { ++fals; continue; }
			int first = -1, nbad = 0; bool w = false;
			for (int q = 0; q < g.n; ++q) {
				const int a = (int)((unsigned)g.v[q] - (unsigned)(q ? g.v[q - 1] : 0)), b = e.v[q] - (q ? e.v[q - 1] : 0);
				if (a != b) { ++nbad; if (first < 0) first = q; if (a < 0 || a > 1000) w = true; }
				if (mix) { ++cwCalls; if (g.w[q] != e.w[q]) { if (!cwBad++) printf("GDI EVENT charwidth thread %d round %d line %d index %d got %d want %d\n", t, x / nLines, x % nLines, q, g.w[q], e.w[q]); } }
			}
			if (first < 0) continue;
			if (w) ++wild; else ++plausible;
			if (x >= nLines) ++late;
			if (shown < 2 || !w) { ++shown; printf("GDI EVENT extent thread %d round %d line %d: %d char(s) wrong, first index %d width %d (0x%08X) want %d\n", t, x / nLines, x % nLines, nbad, first,
				(int)((unsigned)g.v[first] - (unsigned)(first ? g.v[first - 1] : 0)), (unsigned)g.v[first] - (unsigned)(first ? g.v[first - 1] : 0), e.v[first] - (first ? e.v[first - 1] : 0)); }
		}
		int appBad = 0;
		for (auto& v : appCx) for (size_t x = 0; x < v.size(); ++x) if (v[x] != ref[x % nLines].v[ref[x % nLines].n - 1]) ++appBad;
		int re[4] = {}, reStillWrong = 0;
		for (int t = 0; t < threads; ++t) for (int x = 0; x < nLines * rounds; ++x) {
			const Got& g = got[t][x]; if (!g.n) continue;
			++re[g.re];
			if (g.re == 1 && memcmp(g.v, ref[x % nLines].v, g.n * sizeof(int))) ++reStillWrong;
		}
		if (app) printf("GDI REMEASURE none %d fixed %d same %d stillwild %d fixedbutwrong %d\n", re[0], re[1], re[2], re[3], reStillWrong);
		if (app) printf("GDI APP wrong GetTextExtentPoint32W %d\n", appBad);
		printf("GDI COUNT %ls calls %d wild %d plausible %d false %d late %d cwcalls %d cwbad %d\n", speed.c_str(), calls, wild, plausible, fals, late, cwCalls, cwBad);
		fflush(stdout);
		ExitProcess(0);
	}

	// 使い捨て: アプリが渡す lpDx がおかしい場合（S-25 の調査）。1 プロセスで 1 通りだけ描く。--rounds が番号
	auto badDx = [&]() {
		wchar_t envFace[64] = {}; GetEnvironmentVariableW(L"BADFACE", envFace, 64);
		const wchar_t* s = wcsstr(envFace, L"Emoji") ? L"\u2600\u2764\u263A\u2600\u2764ABCDE" : L"\u6F22\u5B57\u30C6\u30B9\u30C8ABCDE";
		const int n = 10;
		const unsigned G[] = { 0x08000000, 0x20000000, 0x2BB02970, 0x2EC1F161, 0x3FFFFFFF, 0x51001A3D, 0x60000000, 0x7FFFFFF0 };
		const int nG = 8, nP = 7, id = rounds - 1;
		int dx[10];
		for (int i = 0; i < n; ++i) dx[i] = i < 5 ? 20 : 11;
		char name[80];
		if (id < nG * nP) {
			const int g = (int)G[id % nG];
			switch (id / nG) {
			case 0: dx[0] = -g; dx[1] = g; strcpy_s(name, "[0]=-G [1]=+G"); break;
			case 1: dx[0] = g; dx[1] = -g; strcpy_s(name, "[0]=+G [1]=-G"); break;
			case 2: dx[0] = -g; strcpy_s(name, "[0]=-G"); break;
			case 3: dx[0] = g; strcpy_s(name, "[0]=+G"); break;
			case 4: dx[5] = g; dx[6] = -g; strcpy_s(name, "[5]=+G [6]=-G"); break;
			case 5: dx[5] = -g; strcpy_s(name, "[5]=-G"); break;
			case 6: dx[n - 1] = g; strcpy_s(name, "[last]=+G"); break;
			}
			printf("BADDX %d %s G=0x%08X\n", id + 1, name, (unsigned)g);
		} else if (id >= 76) {   // S-25 の確認で足した分: 大きさ・位置・形を乱数で決める
			unsigned x = 88172645u + id * 104729u;
			auto rnd = [&]() { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return x; };
			for (int i = 0; i < 20; ++i) rnd();
			const int kind = rnd() % 4, at = rnd() % (n - 1); const unsigned g = rnd();
			if (kind == 0) { dx[at] = (int)g; dx[at + 1] = (int)(0u - g); }
			else if (kind == 1) dx[at] = (int)g;
			else if (kind == 2) { dx[at] = (int)g; dx[rnd() % n] = (int)(0u - g + 11); }
			else { const unsigned h = rnd(); dx[0] = (int)g; dx[3] = (int)h; dx[7] = (int)(0u - g - h); }
			printf("BADDX %d extra kind %d at %d G=0x%08X\n", id + 1, kind, at, g);
		} else {   // 初期化し忘れた配列を模した乱数
			unsigned x = 2463534242u + id * 7919u;
			for (int i = 0; i < n; ++i) { x ^= x << 13; x ^= x >> 17; x ^= x << 5; dx[i] = (int)x; }
			printf("BADDX %d random\n", id + 1);
		}
		fflush(stdout);
		Canvas c; c.Create(800, 100);
		for (int i = 0; i < 800 * 100; ++i) c.bits[i] = 0xFFFFFF;
		LOGFONTW lf = {}; lf.lfHeight = -20; lf.lfCharSet = DEFAULT_CHARSET;
		lstrcpynW(lf.lfFaceName, envFace[0] ? envFace : cases.back().face.c_str(), LF_FACESIZE);
		HFONT f = CreateFontIndirectW(&lf); SelectObject(c.dc, f);
		SetBkMode(c.dc, TRANSPARENT);
		const BOOL r = ExtTextOutW(c.dc, 8, 8, 0, nullptr, s, n, dx);
		GdiFlush();
		int ink = 0; for (int i = 0; i < 800 * 100; ++i) ink += (c.bits[i] & 0xFFFFFF) != 0xFFFFFF;
		printf("BADDX %d returned %d ink %d hash %016llx\n", id + 1, r, ink, (unsigned long long)HashCanvas(c).hash);
		fflush(stdout);
		ExitProcess(0);
	};
	if (speed == L"plainbaddx") badDx();
	// inject: --rounds = モード（0 = 差し替えなし）+ 10 なら文字番号で描く。pdynull: lpDx が NULL なのに ETO_PDY（S-26 の確認）
	auto injDraw = [&](const char* tag, bool gi, UINT opt) {
		const wchar_t* s = L"\u6F22\u5B57\u6587\u5B57\u5E45\u306E\u8A66\u9A13"; const int n = 8;
		Canvas c; c.Create(600, 60);
		for (int i = 0; i < c.w * c.h; ++i) c.bits[i] = 0xFFFFFF;
		LOGFONTW lf = {}; lf.lfHeight = -16; lf.lfCharSet = DEFAULT_CHARSET; lstrcpynW(lf.lfFaceName, cases.back().face.c_str(), LF_FACESIZE);
		SelectObject(c.dc, CreateFontIndirectW(&lf)); SetBkMode(c.dc, TRANSPARENT);
		WORD g[8]; GetGlyphIndicesW(c.dc, s, n, g, 0);
		g_injCalls = 0;
		const BOOL r = ExtTextOutW(c.dc, 8, 8, opt | (gi ? ETO_GLYPH_INDEX : 0), nullptr, gi ? (LPCWSTR)g : s, n, nullptr);
		GdiFlush();
		int ink = 0; for (int i = 0; i < c.w * c.h; ++i) ink += (c.bits[i] & 0xFFFFFF) != 0xFFFFFF;
		printf("INJ %s returned %d calls %d ink %d hash %016llx\n", tag, r, g_injCalls, ink, (unsigned long long)HashCanvas(c).hash);
		fflush(stdout); ExitProcess(0);
	};
	if (speed == L"plaininject") injDraw("gdi", rounds >= 10, 0);
	if (speed == L"plainpdynull") injDraw("gdi", false, ETO_PDY);

	HMODULE hCore = LoadLibraryW(dllPath.c_str());
	if (hCore) g_s24dump = (PFN_S24Dump)GetProcAddress(hCore, "S24Dump");
	const double tl1 = NowMs();
	if (!hCore) {
		Fail("LoadLibrary failed, error %lu", GetLastError());
		if (g_out) fclose(g_out);
		return 3;
	}
	Info("LoadLibrary: %.2f ms", tl1 - tl0);

	const bool etoPatched = memcmp(etoBefore, etoBody, sizeof(etoBefore)) != 0;
	Info("ExtTextOutW %s: before %s after %s", etoPatched ? "patched" : "NOT patched",
		Bytes(etoBefore, 8).c_str(), Bytes(etoBody, 8).c_str());
	{
		const bool dwAfter = GetModuleHandleW(L"dwrite.dll") != nullptr;
		const bool d2dAfter = GetModuleHandleW(L"d2d1.dll") != nullptr;
		std::string dwHead = "-";
		if (HMODULE dw = GetModuleHandleW(L"dwrite.dll"))
			if (auto p = (const uint8_t*)GetProcAddress(dw, "DWriteCreateFactory")) dwHead = Bytes(p, 5);
		Info("IsRunAsUser (same check as MacType): %s", IsRunAsUserLikeMacType() ? "yes" : "no");
		Info("dwrite.dll loaded: before %s, after %s; d2d1.dll: before %s, after %s; DWriteCreateFactory head %s%s",
			dwBefore ? "yes" : "no", dwAfter ? "yes" : "no", d2dBefore ? "yes" : "no", d2dAfter ? "yes" : "no",
			dwHead.c_str(), (dwHead.size() >= 2 && dwHead.compare(0, 2, "e9") == 0) ? " (jmp: likely hooked)" : "");
	}

	int failures = 0;
	std::vector<Result> mt(cases.size());

	if (speed == L"baddx") badDx();
	if (speed == L"edge" || speed == L"first") {
		// 使い捨て（S-25）: 左右の端で文字が一部だけ見切れる場合。1px ずつずらして描き、1 回ごとに画素のハッシュを出す
		struct EF { const wchar_t* face; bool italic; int h; const wchar_t* s[2]; };
		const wchar_t* la = L"fWjWi"; const wchar_t* ja = L"\u6F22W\u5B57\u6F22i"; const wchar_t* em = L"\u2600\u2764\u263A\u2600i";
		const std::wstring jp = cases.back().face;
		const EF fs[] = { { L"Segoe UI", false, -13, { la, ja } }, { L"Times New Roman", true, -24, { la, nullptr } }, { L"Arial", true, -17, { la, nullptr } },
			{ jp.c_str(), false, -16, { la, ja } }, { L"MS Gothic", false, -13, { la, ja } }, { L"@MS Gothic", false, -16, { la, ja } }, { L"Segoe UI Emoji", false, -20, { em, nullptr } } };
		const int W = 150, H = 40;
		Canvas c; c.Create(W, H);
		SetBkMode(c.dc, TRANSPARENT); SetTextColor(c.dc, RGB(20, 40, 120));
		std::string out; int total = 0, cut = 0; char line[200];
		auto draw = [&](const char* g, int a, int b2, const wchar_t* face, const wchar_t* s, int x, UINT opt, const RECT* rc, const INT* dx) {
			for (int i = 0; i < W * H; ++i) c.bits[i] = 0xF0F0F0 - (i * 5 % 32) * 0x010101;
			const std::vector<uint32_t> before(c.bits, c.bits + W * H);
			ExtTextOutW(c.dc, x, 6, opt, rc, s, (int)wcslen(s), dx);
			GdiFlush();
			int ink = 0; for (int i = 0; i < W * H; ++i) ink += ((c.bits[i] ^ before[i]) & 0xFFFFFF) != 0;
			sprintf_s(line, "EDGE %s %ls/%d %d %d ink %d hash %016llx\n", g, face, s[0], a, b2, ink, (unsigned long long)HashCanvas(c).hash);
			out += line; ++total;
			return ink;
		};
		if (speed == L"first") {   // プロセスで最初の 1 回と、同じものを続けて 2 回。画素が回ごとに揺れるか
			LOGFONTW lf = {}; lf.lfHeight = -13; lf.lfCharSet = DEFAULT_CHARSET; lstrcpynW(lf.lfFaceName, L"Segoe UI", LF_FACESIZE);
			SelectObject(c.dc, CreateFontIndirectW(&lf));
			{ SIZE z = {}; INT ext[8] = {}; GetTextExtentExPointW(c.dc, la, 5, 0, nullptr, ext, &z); }   // 1 回目の edge と同じ順番にする
			std::vector<uint32_t> shot[3]; unsigned long long h[3];
			for (int q = 0; q < 3; ++q) { draw("first", q, 0, L"Segoe UI", la, 40, 0, nullptr, nullptr); h[q] = HashCanvas(c).hash; shot[q].assign(c.bits, c.bits + W * H); }
			int d = 0, x0 = W, x1 = -1;
			for (int i = 0; i < W * H; ++i) if (shot[0][i] != shot[2][i]) { ++d; x0 = std::min<int>(x0, i % W); x1 = std::max<int>(x1, i % W); }
			if (d) for (int y = 0, left = 24; y < H; ++y) for (int x = 0; x < W && left; ++x) if (shot[0][y * W + x] != shot[2][y * W + x]) { --left; printf("FIRSTPX %d,%d %06x then %06x\n", x, y, shot[0][y * W + x] & 0xFFFFFF, shot[2][y * W + x] & 0xFFFFFF); }
			printf("FIRST %016llx %016llx %016llx diffpixels %d x %d..%d\n", h[0], h[1], h[2], d, x0, x1);
			fflush(stdout); ExitProcess(0);
		}
		for (const EF& e : fs) {   // 2 文字。後ろの細い文字を左へ戻して、前の文字が作業用ビットマップの右端をまたぐようにする
			LOGFONTW lf = {}; lf.lfHeight = e.h; lf.lfItalic = e.italic; lf.lfCharSet = DEFAULT_CHARSET; lstrcpynW(lf.lfFaceName, e.face, LF_FACESIZE);
			HFONT f = CreateFontIndirectW(&lf); HGDIOBJ of = SelectObject(c.dc, f);
			const wchar_t* lead = wcsstr(e.face, L"Emoji") ? L"\u2600\u2764\u263A\u2B50\u26A1" : L"ABDEFHKLMNPRTUWbhkmn\u56FD\u56DE\u65E5\u76EE\u6F22\u5B57\u6A2A\u5185";
			for (const wchar_t* q = lead; *q; ++q) for (int k = -36; k <= 4; ++k) {
				const wchar_t two[3] = { *q, L'i', 0 }; const INT d2[2] = { k, 4 };
				draw("cacheR", *q, k, e.face, two, 50, 0, nullptr, d2);
			}
			SelectObject(c.dc, of); DeleteObject(f);
		}
		for (const EF& e : fs) for (const wchar_t* s : e.s) {
			if (!s) continue;
			LOGFONTW lf = {}; lf.lfHeight = e.h; lf.lfItalic = e.italic; lf.lfCharSet = DEFAULT_CHARSET; lstrcpynW(lf.lfFaceName, e.face, LF_FACESIZE);
			HFONT f = CreateFontIndirectW(&lf); HGDIOBJ of = SelectObject(c.dc, f);
			const int n = (int)wcslen(s); SIZE z = {}; INT ext[8] = {}, dx[8];
			GetTextExtentExPointW(c.dc, s, n, 0, nullptr, ext, &z);
			for (int i = n - 1; i > 0; --i) ext[i] -= ext[i - 1];
			const int full = draw("full", 0, 0, e.face, s, 40, 0, nullptr, nullptr);
			auto count = [&](int ink) { if (ink > 0 && ink < full) ++cut; };
			for (int x = -z.cx - 6; x <= 6; ++x) count(draw("dcL", x, 0, e.face, s, x, 0, nullptr, nullptr));                 // 画面の左端
			for (int x = W - z.cx - 6; x <= W + 6; ++x) count(draw("dcR", x, 0, e.face, s, x, 0, nullptr, nullptr));           // 画面の右端
			for (int l = 34; l <= 46 + z.cx; ++l) {                                                                          // 切り抜き枠の左右
				RECT rc = { l, 0, l + 9, H };
				count(draw("clip", l, 0, e.face, s, 40, ETO_CLIPPED, &rc, nullptr));
				count(draw("clipo", l, 0, e.face, s, 40, ETO_CLIPPED | ETO_OPAQUE, &rc, nullptr));
			}
			for (int at = 0; at < n; ++at) for (int k = -75; k <= 75; ++k) {                                                 // 作業用ビットマップの端（lpDx で文字を重ねる・逆に戻す）
				memcpy(dx, ext, sizeof(dx)); dx[at] = k;
				draw("dx", at, k, e.face, s, 50, 0, nullptr, dx);
			}
			for (int k = -20; k <= 20; ++k) { for (int i = 0; i < n; ++i) dx[i] = k; draw("dxall", k, 0, e.face, s, 60, 0, nullptr, dx); }
			SelectObject(c.dc, of); DeleteObject(f);
		}
		fputs(out.c_str(), stdout);
		printf("EDGETOTAL cases %d, partly cut at the DC edge or clip box %d\n", total, cut);
		fflush(stdout); ExitProcess(0);
	}
	if (speed == L"pdynull") injDraw("pdynull", false, ETO_PDY);
	if (speed == L"inject") {
		g_injMode = rounds % 10 - 1;
		const int a = PatchIat(hCore, "GetTextExtentExPointW", (void*)InjW), b = PatchIat(hCore, "GetTextExtentExPointI", (void*)InjI);
		if (!a || !b) { printf("FAIL: IAT %d %d\n", a, b); fflush(stdout); ExitProcess(1); }
		char tag[32]; sprintf_s(tag, "mode%d%s", g_injMode, rounds >= 10 ? " glyph" : ""); injDraw(tag, rounds >= 10, 0);
	}
	if (speed == L"odd") {
		// 使い捨て: 幅が特別になる設定（S-24 b の誤判定を見る）。1 本だけで描く
		const wchar_t* comb = L"e\u0301a\u0308o\u0302x";
		const wchar_t* kana = L"\u304B\u3099\u304D\u3099\u306F\u309A\u3042";
		const wchar_t* viet = L"Tie\u0302\u0301ng Vie\u0323\u0302t";
		const wchar_t* kan = L"\u6F22\u5B57";
		struct Odd { const char* name; const wchar_t* face; int h; const wchar_t* s; int extra; int just; int win; bool gi; };
		const wchar_t* jp = cases.back().face.c_str();
		const Odd odd[] = {
			{ "combining latin SegoeUI", L"Segoe UI", -24, comb }, { "combining latin Arial", L"Arial", -24, comb }, { "combining latin Times", L"Times New Roman", -40, comb },
			{ "combining kana", jp, -24, kana }, { "combining kana YuGothic", L"Yu Gothic", -24, kana }, { "combining viet", L"Segoe UI", -24, viet }, { "combining only", L"Segoe UI", -24, L"\u0301\u0308\u0302" },
			{ "ZWJ and controls", L"Segoe UI", -24, L"a\u200Db\u200Cc\u200B" },
			{ "extra -3", L"Segoe UI", -24, L"Spacing", -3 }, { "extra -16", L"Segoe UI", -24, L"Spacing", -16 }, { "extra -100", L"Segoe UI", -24, L"Spacing", -100 }, { "extra -100 kanji", jp, -24, L"\u6F22\u5B57\u6587\u5B57", -100 },
			{ "extra +50", L"Segoe UI", -24, L"Spacing", 50 }, { "extra +40000", L"Segoe UI", -24, L"Sp", 40000 }, { "extra -40000", L"Segoe UI", -24, L"Spa", -40000 },
			{ "height 300", jp, -300, kan }, { "height 2000", jp, -2000, kan }, { "height 4000", L"Arial", -4000, L"W" }, { "height 30000", L"Arial", -30000, L"Wi" }, { "height 60000", L"Arial", -60000, L"Wi" },
			{ "justify 30", L"Segoe UI", -24, L"a b c", 0, 30 }, { "justify 40000", L"Segoe UI", -24, L"a b", 0, 40000 },
			{ "logical x100", jp, -2400, kan, 0, 0, 100 }, { "logical x3000", jp, -72000, kan, 0, 0, 3000 }, { "logical x3000 latin", L"Segoe UI", -72000, L"Wide", 0, 0, 3000 },
			{ "glyph index", L"Segoe UI", -24, L"Glyphs", 0, 0, 0, true }, { "glyph index extra -16", L"Segoe UI", -24, L"Glyphs", -16, 0, 0, true }, { "glyph index extra +40000", L"Segoe UI", -24, L"Gl", 40000, 0, 0, true },
			{ "glyph index height 300", jp, -300, kan, 0, 0, 0, true },
		};
		for (const Odd& o : odd) {
			Canvas c; c.Create(900, 400);
			for (int i = 0; i < c.w * c.h; ++i) c.bits[i] = 0xFFFFFF;
			if (o.win) { SetMapMode(c.dc, MM_ANISOTROPIC); SetWindowExtEx(c.dc, o.win * 100, o.win * 100, nullptr); SetViewportExtEx(c.dc, 100, 100, nullptr); }
			LOGFONTW lf = {}; lf.lfHeight = o.h; lf.lfCharSet = DEFAULT_CHARSET; lstrcpynW(lf.lfFaceName, o.face, LF_FACESIZE);
			HFONT f = CreateFontIndirectW(&lf); HGDIOBJ of = SelectObject(c.dc, f);
			SetBkMode(c.dc, TRANSPARENT);
			if (o.extra) SetTextCharacterExtra(c.dc, o.extra);
			if (o.just) SetTextJustification(c.dc, o.just, 1);
			const int n = (int)wcslen(o.s);
			WORD gi[32] = {}; const wchar_t* str = o.s;
			if (o.gi) { GetGlyphIndicesW(c.dc, o.s, n, gi, 0); str = (const wchar_t*)gi; }
			int v[2][32] = {}; SIZE p = {}; BOOL ok[2];
			for (int q = 0; q < 2; ++q) ok[q] = o.gi ? GetTextExtentExPointI(c.dc, gi, n, 0, nullptr, v[q], &p) : GetTextExtentExPointW(c.dc, str, n, 0, nullptr, v[q], &p);
			int mn = 1 << 30, mx = -(1 << 30);
			for (int q = 0; q < n; ++q) { const int a = v[0][q] - (q ? v[0][q - 1] : 0); mn = std::min<int>(mn, a); mx = std::max<int>(mx, a); }
			const int u = o.win ? o.win : 1;
			ExtTextOutW(c.dc, 300 * u, 20 * u, o.gi ? ETO_GLYPH_INDEX : 0, nullptr, str, n, nullptr);
			GdiFlush();
			int ink = 0; for (int i = 0; i < c.w * c.h; ++i) ink += (c.bits[i] & 0xFFFFFF) != 0xFFFFFF;
			printf("ODD %s: width %d..%d rule %s repeat %s ink %d hash %016llx\n", o.name, mn, mx, (mx > 0x7FFF || mn < -0x7FFF) ? "FIRES" : "quiet",
				ok[0] && ok[1] && !memcmp(v[0], v[1], sizeof(v[0])) ? "same" : "DIFFERS", ink, (unsigned long long)HashCanvas(c).hash);
			fflush(stdout);
			SelectObject(c.dc, of); DeleteObject(f); c.Destroy();
		}
		ExitProcess(0);
	}
	if (!speed.empty()) {
		// ---- 使い捨て（test/p05-speed）: 複数スレッドの速度を、周ごと・条件ごとに測る
		const int n = (int)cases.size() - 1;   // 最後の漢字 2400 字は除く
		if (speed == L"same" || speed == L"spread") {
			// same: 全スレッドが同じケースを同時に描く（ふつうの T-01 と同じ）。spread: 開始位置をずらし、別々のケースを描く
			const bool same = speed == L"same";
			std::vector<std::vector<double>> draw(rounds, std::vector<double>(threads));
			std::vector<double> start(rounds + 1);
			Barrier bar(threads);
			auto worker = [&](int t) {
				CanvasSet cs;
				for (int r = 0; r < rounds; ++r) {
					bar.Wait();
					if (t == 0) start[r] = NowMs();
					for (int i = 0; i < n; ++i) {
						if (same) bar.Wait();
						const Case& k = cases[same ? i : (i + n / threads * t) % n];
						draw[r][t] += DrawCase(k, *cs.Get(k.w, k.h)).drawMs;
					}
				}
				bar.Wait();
				if (t == 0) start[rounds] = NowMs();
			};
			std::vector<std::thread> ths;
			for (int t = 0; t < threads; ++t) ths.emplace_back(worker, t);
			for (auto& th : ths) th.join();
			for (int r = 0; r < rounds; ++r) {
				double sum = 0;
				for (double d : draw[r]) sum += d;
				printf("SPEED %ls round%d wall %.1f draw %.1f\n", speed.c_str(), r + 1, start[r + 1] - start[r], sum);
			}
		} else if (speed == L"sweepsame" || speed == L"sweepdiff" || speed == L"sweepapp") {
			// 漢字 2400 字だけを描く（間引きで、毎周ほとんどの文字がキャッシュにない）。
			// sweepsame: 全スレッドが同じ大きさで同時に描く（ふつうの T-01 と同じ）。sweepdiff: スレッドごとに大きさを変える
			const bool same = speed != L"sweepdiff";
			const bool appMode = speed == L"sweepapp";   // 後ろ半分のスレッドは、描かずに GetTextExtentPoint32W で測るだけ
			volatile LONG* adds = (volatile LONG*)GetProcAddress(GetModuleHandleW(dllPath.c_str()), "g_t01_adds");
			Barrier bar(threads);
			std::vector<double> draw(threads);
			std::vector<std::vector<uint64_t>> hashes(rounds, std::vector<uint64_t>(threads));
			std::vector<std::vector<uint32_t>> shot(threads);
			auto worker = [&](int t) {
				CanvasSet cs;
				Case k = cases[n];
				if (!same) k.height = -(14 + t);
				k.w = kSweepPerLine * (-k.height) + 40;
				k.h = (int)((g_sweepText.size() + kSweepPerLine - 1) / kSweepPerLine) * (-k.height + 6) + 20;
				for (int r = 0; r < rounds; ++r) {
					if (same) bar.Wait();
					if (t == 0) g_round = r;
					if (appMode && t >= threads / 2) {
						Canvas& cv = *cs.Get(k.w, k.h);
						LOGFONTW lf = {};
						lf.lfHeight = k.height; lf.lfWeight = k.weight; lf.lfCharSet = DEFAULT_CHARSET;
						lstrcpynW(lf.lfFaceName, k.face.c_str(), LF_FACESIZE);
						HFONT f = CreateFontIndirectW(&lf); HGDIOBJ of = SelectObject(cv.dc, f);
						for (size_t i = 0; i < g_sweepText.size(); i += kSweepPerLine) { SIZE sz = {}; GetTextExtentPoint32W(cv.dc, g_sweepText.c_str() + i, (int)std::min<size_t>(kSweepPerLine, g_sweepText.size() - i), &sz); }
						SelectObject(cv.dc, of); DeleteObject(f);
						continue;
					}
					const Result res = DrawCase(k, *cs.Get(k.w, k.h));
					draw[t] += res.drawMs;
					hashes[r][t] = res.hash;
					if (same && r == 0) { const Canvas& cv = *cs.Get(k.w, k.h); shot[t].assign(cv.bits, cv.bits + (size_t)cv.w * cv.h); }
				}
			};
			const LONG a0 = adds ? *adds : 0;
			g_mtStart = GetTickCount64();
			const double t0 = NowMs();
			std::vector<std::thread> ths;
			for (int t = 0; t < threads; ++t) ths.emplace_back(worker, t);
			for (auto& th : ths) th.join();
			const double el = NowMs() - t0;
			double sum = 0;
			for (double d : draw) sum += d;
			printf("SPEED %ls time wall %.1f draw %.1f\n", speed.c_str(), el, sum);
			printf("SPEED %ls adds wall %ld draw 0\n", speed.c_str(), adds ? *adds - a0 : -1);
			if (same) {
				// 1 本になってから描き直したものを正解として、画素の違うものを数える
				CanvasSet cs;
				Case k = cases[n];
				k.w = kSweepPerLine * (-k.height) + 40;
				k.h = (int)((g_sweepText.size() + kSweepPerLine - 1) / kSweepPerLine) * (-k.height + 6) + 20;
				const uint64_t ref = DrawCase(k, *cs.Get(k.w, k.h)).hash;
				{	// 1 周目で画素の違うスレッドは、どの行のどこが違うかを出す
					const Canvas& cv = *cs.Get(k.w, k.h);
					const int lineH = -k.height + 6;
					for (int t = 0; t < threads; ++t) {
						if (hashes[0][t] == ref || !hashes[0][t]) continue;
						int shown = 0;
						for (int line = 0; line * lineH + 6 < cv.h; ++line) {
							int x0 = 1 << 30, x1 = -1, cnt = 0, ink = 0, inkRef = 0;
							for (int y = line * lineH + 6; y < (line + 1) * lineH + 6 && y < cv.h; ++y)
								for (int x = 0; x < cv.w; ++x) {
									const uint32_t a = shot[t][(size_t)y * cv.w + x], b = cv.bits[(size_t)y * cv.w + x];
									if ((a & 0xFFFFFF) != 0xFFFFFF) ++ink;
									if ((b & 0xFFFFFF) != 0xFFFFFF) ++inkRef;
									if (a != b) { ++cnt; if (x < x0) x0 = x; if (x > x1) x1 = x; }
								}
							if (cnt && shown++ < 4) printf("PIXDIFF thread %d line %d: %d px differ, x %d..%d (char %d..%d), ink %d want %d\n", t, line, cnt, x0, x1, (x0 - 8) / -k.height, (x1 - 8) / -k.height, ink, inkRef);
						}
						printf("PIXDIFF thread %d: %d line(s)\n", t, shown);
					}
				}
				for (int r = 0; r < rounds; ++r) {
					int bad = 0;
					for (uint64_t h : hashes[r]) bad += h && h != ref;
					printf("PIXELS round %d bad %d of %d ref %016llx\n", r + 1, bad, threads, (unsigned long long)ref);
				}
			}
			if (g_s24dump) fputs(g_s24dump(0), stdout);
		} else {
			// mixed: 2 本はキャッシュに載った文字だけを描き、その間ずっと、別の 2 本が新しい文字をラスタライズする
			{
				CanvasSet cs;
				for (int i = 0; i < n; ++i) DrawCase(cases[i], *cs.Get(cases[i].w, cases[i].h));
			}
			std::atomic<bool> stop{ false };
			std::atomic<int> coldDone{ 0 };
			auto cold = [&](int t) {
				for (int j = t; !stop; j += 2) {
					CanvasSet cs;
					Case k = cases[n];
					k.height = -(20 + j % 30);
					k.weight = (j / 30 % 2) ? FW_BOLD : FW_NORMAL;
					k.w = kSweepPerLine * (-k.height) + 40;
					k.h = (int)((g_sweepText.size() + kSweepPerLine - 1) / kSweepPerLine) * (-k.height + 6) + 20;
					DrawCase(k, *cs.Get(k.w, k.h));
					++coldDone;
				}
			};
			double draw[2] = {};
			auto warm = [&](int t) {
				CanvasSet cs;
				for (int r = 0; r < rounds; ++r)
					for (int i = 0; i < n; ++i) {
						const Case& k = cases[(i + n / 2 * t) % n];
						draw[t] += DrawCase(k, *cs.Get(k.w, k.h)).drawMs;
					}
			};
			std::thread c0(cold, 0), c1(cold, 1);
			Sleep(300);
			const double t0 = NowMs();
			std::thread w0(warm, 0), w1(warm, 1);
			w0.join(); w1.join();
			const double el = NowMs() - t0;
			const int done = coldDone;
			stop = true; c0.join(); c1.join();
			printf("SPEED mixed warm wall %.1f draw %.1f\n", el, draw[0] + draw[1]);
			printf("SPEED mixed cold wall %.3f draw %.3f\n", el / (done ? done : 1), 0.0);   // 新しい文字の側: 1 枚あたり
		}
		fflush(stdout);
		ExitProcess(0);
	}

	if (threads == 0) {
		// ---- 単スレッド
		// 時間は「文字を描く部分」だけを足し合わせる（下地の塗りとハッシュ計算は除く）
		CanvasSet cs;
		double cold = 0;
		for (size_t i = 0; i < cases.size(); ++i) {
			mt[i] = DrawCase(cases[i], *cs.Get(cases[i].w, cases[i].h));
			cold += mt[i].drawMs;
		}
		Info("mactype pass 1 (cold cache): %.1f ms drawing", cold);
		if (repeat > 1) {
			int unstable = 0;
			double warm = 0;
			for (int r = 1; r < repeat; ++r)
				for (size_t i = 0; i < cases.size(); ++i) {
					Result x = DrawCase(cases[i], *cs.Get(cases[i].w, cases[i].h));
					warm += x.drawMs;
					if (x.hash != mt[i].hash) {
						if (unstable++ < 10)
							Fail("pass %d differs from pass 1: %s", r + 1, ToUtf8(cases[i].id).c_str());
					}
				}
			Info("mactype pass 2..%d (warm): %.1f ms drawing, %.2f ms/pass", repeat, warm, warm / (repeat - 1));
			Info("TIME cold_ms=%.1f warm_ms_per_pass=%.2f passes=%d cases=%u", cold, warm / (repeat - 1), repeat - 1,
				(unsigned)cases.size());
			if (unstable) { Fail("%d renders differ from pass 1", unstable); ++failures; }
		}
	} else {
		// ---- 複数スレッド: 全スレッドが同じケースを同時に描く。1 周目はキャッシュにない文字を同時に描くことになる
		std::vector<std::vector<uint64_t>> hashes(cases.size(), std::vector<uint64_t>((size_t)threads * rounds));
		std::vector<uint32_t> color0(cases.size());
		Barrier bar(threads);
		auto worker = [&](int t) {
			CanvasSet cs;
			for (int r = 0; r < rounds; ++r)
				for (size_t i = 0; i < cases.size(); ++i) {
					bar.Wait();
					Result x = DrawCase(cases[i], *cs.Get(cases[i].w, cases[i].h));
					hashes[i][(size_t)r * threads + t] = x.hash;
					if (r == 0 && t == 0) color0[i] = x.colorPx;
				}
		};
		const double t0 = NowMs();
		std::vector<std::thread> ths;
		for (int t = 0; t < threads; ++t) ths.emplace_back(worker, t);
		for (auto& th : ths) th.join();
		const double el = NowMs() - t0;
		Info("multithread: %d threads x %d rounds x %u cases: %.1f ms", threads, rounds, (unsigned)cases.size(), el);
		Info("TIME mt_ms=%.1f threads=%d rounds=%d cases=%u", el, threads, rounds, (unsigned)cases.size());
		int bad = 0;
		for (size_t i = 0; i < cases.size(); ++i) {
			mt[i].hash = hashes[i][0];
			mt[i].colorPx = color0[i];
			int diff = 0;
			for (uint64_t h : hashes[i]) if (h != hashes[i][0]) ++diff;
			if (diff) {
				++bad;
				if (bad <= 10) Fail("threads disagree on %s (%d of %d renders differ from thread 0 round 1)",
					ToUtf8(cases[i].id).c_str(), diff, threads * rounds);
			}
		}
		if (bad) { Fail("%d cases differ between threads/rounds", bad); ++failures; }
	}

	// ---- MacType が効いているか（素の GDI と違う画素になっているか）
	// フォント自身が全文字を持つケースだけを必須にする。フォントリンクに頼るケース（欧文フォントで日本語など）は、
	// リンク先の設定（レジストリの SystemLink）次第で MacType が素の GDI に任せることがあるので、数を出すだけ
	if (gdiCheck) {
		int same = 0, noColor = 0, opaqueCases = 0, checked = 0, linked = 0, linkedSame = 0;
		for (size_t i = 0; i < cases.size(); ++i) {
			if (cases[i].linked) {
				++linked;
				if (mt[i].hash == gdi[i].hash) {
					++linkedSame;
					Info("linked case drawn by plain GDI: %s", ToUtf8(cases[i].id).c_str());
				}
				continue;
			}
			++checked;
			if (mt[i].hash == gdi[i].hash) {
				if (same++ < 10) Fail("same pixels as plain GDI (MacType not effective?): %s", ToUtf8(cases[i].id).c_str());
			}
			if (cases[i].mode == DM_OPAQUE) {
				++opaqueCases;
				// AntiAliasMode=4 は LCD で描くので、白地に黒でも色つきの画素が出る。
				// INI が読めずに既定値（AntiAliasMode=0、グレー）になっていれば 0 になる
				if (mt[i].colorPx == 0) {
					if (noColor++ < 10) Fail("no colored pixels on black/white (LCD path not used?): %s", ToUtf8(cases[i].id).c_str());
				}
			}
		}
		Info("effect: %d of %d cases differ from plain GDI; %d of %d black/white cases have LCD color fringes",
			checked - same, checked, opaqueCases - noColor, opaqueCases);
		Info("linked cases (font lacks some glyphs, not required): %d, of which %d drawn by plain GDI", linked, linkedSame);
		if (same) { Fail("%d cases look like plain GDI", same); ++failures; }
		if (noColor) { Fail("%d black/white cases without color fringes", noColor); ++failures; }
	}

	// ---- 結果
	uint64_t all = 0xcbf29ce484222325ULL;
	for (size_t i = 0; i < cases.size(); ++i) {
		for (int b = 0; b < 8; ++b) { all ^= (mt[i].hash >> (b * 8)) & 0xFF; all *= 0x100000001b3ULL; }
		if (g_out)
			fprintf(g_out, "%s\t%s\t%s\t%u\t%u\n", ToUtf8(cases[i].id).c_str(), Hex(mt[i].hash).c_str(),
				gdiCheck ? Hex(gdi[i].hash).c_str() : "-", mt[i].colorPx, gdi[i].colorPx);
	}
	Info("overall hash %s (%u cases)", Hex(all).c_str(), (unsigned)cases.size());
	Info("result: %s", failures ? "FAIL" : "OK");
	if (g_out) fclose(g_out);
	fflush(stdout);
	// MacType は DllMain の DLL_PROCESS_DETACH で、プロセス終了時は何もしない。そのまま終わる
	ExitProcess(failures ? 1 : 0);
}
