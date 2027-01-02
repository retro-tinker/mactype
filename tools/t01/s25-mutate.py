# 使い捨て（S-25）: 範囲の確認をわざと厳しくしすぎた DLL を作る。edge の試験が、端の画素の違いに気づけることを示すため
# mutR: 右端の、見える最後の 2 列（作業用ビットマップの右 4 列は画面に写らない）/ mutL: 左端の、見える 2 列
import sys
p, kind = sys.argv[1], sys.argv[2]
b = open(p, 'rb').read()
R = b'x >= FTGInfo.FTInfo->pCache->Size().cx ||'
L = b'x <= -(int)FTGInfo.FTGlyph->bitmap.width)'
assert b.count(R) == 1 and b.count(L) == 1
if kind == 'mutR': b = b.replace(R, b'x >= FTGInfo.FTInfo->pCache->Size().cx - 6 ||')
else: b = b.replace(L, b'x <= 2 - (int)(FTGInfo.FTGlyph->bitmap.pixel_mode == FT_PIXEL_MODE_LCD ? FTGInfo.FTGlyph->bitmap.width / 3 : FTGInfo.FTGlyph->bitmap.width))')
open(p, 'wb').write(b)
