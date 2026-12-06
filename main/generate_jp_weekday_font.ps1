$ErrorActionPreference = "Stop"

# Weekday font for the ride history: BIZ UDGothic Bold 16 px, 4 bpp, only
# the seven weekday kanji and ASCII parentheses (SIL OFL 1.1, fonts/BIZUDGothic-OFL.txt).
$FontPath = Join-Path $PSScriptRoot "..\fonts\BIZUDGothic-Bold.ttf"
$Output = Join-Path $PSScriptRoot "font_jp_weekday_16.c"

npx --yes lv_font_conv `
    --font $FontPath `
    --size 16 `
    --bpp 4 `
    --symbols "()日月火水木金土" `
    --format lvgl `
    --lv-font-name lv_font_jp_weekday_16 `
    --no-compress `
    -o $Output

if ($LASTEXITCODE -ne 0) {
    throw "Font conversion failed: lv_font_jp_weekday_16 (exit=$LASTEXITCODE)"
}

$Source = [IO.File]::ReadAllText($Output)
$Source = $Source.Replace('#include "lvgl/lvgl.h"', '#include "lvgl.h"')
[IO.File]::WriteAllText($Output, $Source, [Text.UTF8Encoding]::new($false))

Write-Host "Weekday font generated successfully."
