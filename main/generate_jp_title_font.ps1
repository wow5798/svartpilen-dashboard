$ErrorActionPreference = "Stop"

# Song title font: BIZ UDGothic Bold 28 px, 2 bpp (song title and notices; 2 bpp keeps the app
# small, since its rodata is copied into PSRAM) (SIL OFL 1.1, fonts/BIZUDGothic-OFL.txt).
# Characters: fonts/jp_title_charset.txt = ASCII, Latin-1, JIS X 0208 rows 1-8
# (symbols, kana, Greek, Cyrillic, box drawing), rows 16-47 (level 1 kanji) and
# rows 48-84 (level 2 kanji), plus a few cp932 / western extras (7066
# characters). Needs CONFIG_LV_FONT_FMT_TXT_LARGE=y.
$FontPath = Join-Path $PSScriptRoot "..\fonts\BIZUDGothic-Bold.ttf"
$CharsetPath = Join-Path $PSScriptRoot "..\fonts\jp_title_charset.txt"
$Output = Join-Path $PSScriptRoot "font_jp_title_28.c"

if (-not (Test-Path $FontPath)) {
    throw "BIZUDGothic-Bold.ttf not found: $FontPath"
}
$Symbols = [IO.File]::ReadAllText($CharsetPath, [Text.UTF8Encoding]::new($false))

npx --yes lv_font_conv `
    --font $FontPath `
    --size 28 `
    --bpp 2 `
    --symbols $Symbols `
    --format lvgl `
    --lv-font-name lv_font_jp_title_28 `
    --no-compress `
    -o $Output

if ($LASTEXITCODE -ne 0) {
    throw "Font conversion failed: lv_font_jp_title_28 (exit=$LASTEXITCODE)"
}

$Source = [IO.File]::ReadAllText($Output)
$Source = $Source.Replace('#include "lvgl/lvgl.h"', '#include "lvgl.h"')
[IO.File]::WriteAllText($Output, $Source, [Text.UTF8Encoding]::new($false))

Write-Host "Japanese title font generated successfully."
