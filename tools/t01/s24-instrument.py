# 使い捨て（test/s24-trace）: S-24 の記録を ft.cpp / override.cpp に差し込む。
# 使い方: python s24-instrument.py <ソースのフォルダ> <plain|sentinel>
import sys, os, shutil
root, variant = sys.argv[1], sys.argv[2]
here = os.path.dirname(os.path.abspath(__file__))
shutil.copy(os.path.join(here, 's24_trace.h'), os.path.join(root, 's24_trace.h'))

def edit(name, subs):
    p = os.path.join(root, name)
    b = open(p, 'rb').read()
    for old, new, count in subs:
        o = old.replace('\n', '\r\n').encode('utf-8')
        assert b.count(o) >= count, (name, b.count(o), old)
        b = b.replace(o, new.replace('\n', '\r\n').encode('utf-8'), count)
    open(p, 'wb').write(b)

fill = '		for (UINT s24i = 0; s24i < cbString; ++s24i) newdx[s24i] = 0x2BB00000 | s24i;	// 目印\n' if variant == 'sentinel' else ''
edit('override.cpp', [
    ('#include "undocAPI.h"\n', '#include "undocAPI.h"\n#define S24_IMPL\n#include "s24_trace.h"\n', 1),
    ('	CAutoVectorPtr<INT> newdx;\n	if (!lpDx) {\n		newdx.Allocate(cbString);\n',
     '	CAutoVectorPtr<INT> newdx;\n	S24Rec* s24 = S24Get(); ++s24->call; s24->ngl = 0; s24->cb = (int)cbString; s24->sysLpDx = SyslpDx; s24->newdx = NULL; s24->usedLpDx = SyslpDx; s24->r = -1;\n'
     '	if (!lpDx) {\n		newdx.Allocate(cbString);\n' + fill +
     '		s24->newdx = newdx; for (UINT s24i = 0; s24i < cbString && s24i < S24_MAX; ++s24i) s24->prev[s24i] = newdx[s24i];\n', 1),
    ('			r = GetTextExtentExPointI(hdc, (LPWORD)lpString, cbString, 0, NULL, newdx, &p);\n',
     '			r = S24Extent(hdc, lpString, (int)cbString, fuOptions, newdx, &p);\n', 1),
    ('			r = GetTextExtentExPointW(hdc, lpString, cbString, 0, NULL, newdx, &p);\n',
     '			r = S24Extent(hdc, lpString, (int)cbString, fuOptions, newdx, &p);\n', 1),
    ('	int ret = ORIG_ExtTextOutW(hdc, nXStart, nYStart, fuOptions, lprc, lpString, cbString, lpDx);\n	pTLInfo->InExtTextOut(false);\n',
     '	S24Fallback(error);\n	int ret = ORIG_ExtTextOutW(hdc, nXStart, nYStart, fuOptions, lprc, lpString, cbString, lpDx);\n	pTLInfo->InExtTextOut(false);\n', 1),
    ('			lpDx = newdx;\n',
     '			lpDx = newdx; s24->usedLpDx = lpDx; for (UINT s24i = 0; s24i < cbString && s24i < S24_MAX; ++s24i) s24->diff[s24i] = newdx[s24i];\n', 1),
])
edit('ft.cpp', [
    ('							GetCharWidth32W(FTInfo.hdc, wch, wch, &gdi32x);	//有效文字，计算宽度\n',
     '							S24Width(FTInfo.hdc, wch, wch, &gdi32x);	//有效文字，计算宽度\n', 1),
    ('			int j = i;\n			FT_DRAW_STATE st = drState[i];\n', '			int j = i;\n			FT_DRAW_STATE st = drState[i];\n			S24NullGlyph(i, (int)st);\n', 1),
    ('#include "colorinvert.h"\n', '#include "colorinvert.h"\n#include "s24_trace.h"\n', 1),
    # グリフごと（ForEachGetGlyphFT だけ。最初の 1 か所）
    ('			int left = FT_BitmapGlyph((*glyph_bitmap)->ft_glyph)->left;\n',
     '			int left = FT_BitmapGlyph((*glyph_bitmap)->ft_glyph)->left;\n'
     '			if (S24Rec* k = g_s24) {\n'
     '				FT_BitmapGlyph bg = FT_BitmapGlyph((*glyph_bitmap)->ft_glyph);\n'
     '				if (i < S24_MAX) { S24Glyph& q = k->g[i]; q.xBefore = FTInfo.x; q.dx = dx; q.left = left; q.gdi32x = gdi32x; q.cx = cx; q.hit = !glyph_index; q.width = bg->bitmap.width; q.rows = bg->bitmap.rows; q.glyph = bg; q.wch = wch; k->ngl = i + 1; }\n'
     '				if (FTInfo.x < -99999 || FTInfo.x > 99999) InterlockedIncrement(&g_s24cnt[4]);\n'
     '			}\n', 1),
    ('			FTGInfo.AAMode = FTInfo.AAModes[i];\n			TextOutCallback(FTGInfo);\n',
     '			FTGInfo.AAMode = FTInfo.AAModes[i];\n'
     '			if (S24Rec* k = g_s24) {\n'
     '				if (i == 0) { k->xBase = FTInfo.xBase; k->px = FTInfo.px; k->cache = cache.Size(); k->pixels = cache.GetPixels(); for (int q = 0; q < cbString && q < S24_MAX; ++q) k->Dx[q] = FTInfo.Dx[q]; }\n'
     '				k->drawI = i; k->drawX = FTInfo.x; k->drawLeft = FTGInfo.FTGlyph->left; k->drawTop = FTGInfo.FTGlyph->top; k->drawW = FTGInfo.FTGlyph->bitmap.width; k->drawRows = FTGInfo.FTGlyph->bitmap.rows; k->drawPitch = FTGInfo.FTGlyph->bitmap.pitch; k->drawMode = FTGInfo.FTGlyph->bitmap.pixel_mode; k->drawBuf = FTGInfo.FTGlyph->bitmap.buffer; k->drawGlyph = FTGInfo.FTGlyph;\n'
     '			}\n'
     '			TextOutCallback(FTGInfo);\n', 1),
])
print('instrumented', root, variant)
