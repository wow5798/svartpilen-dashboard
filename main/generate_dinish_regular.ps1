$ErrorActionPreference = "Stop"

$FontPath = Join-Path $PSScriptRoot "..\fonts\DINish-Regular.ttf"
if (-not (Test-Path $FontPath)) {
    throw "DINish-Regular.ttf not found: $FontPath"
}

$Sizes = @(14, 16, 20, 28, 40)
foreach ($Size in $Sizes) {
    $FontName = "lv_font_dinish_regular_$Size"
    $Output = Join-Path $PSScriptRoot "font_dinish_regular_$Size.c"

    npx --yes lv_font_conv `
        --font $FontPath `
        --size $Size `
        --bpp 4 `
        --range 0x20-0x7e,0xb0 `
        --format lvgl `
        --lv-font-name $FontName `
        --no-compress `
        -o $Output

    if ($LASTEXITCODE -ne 0) {
        throw "Font conversion failed: $FontName (exit=$LASTEXITCODE)"
    }
}

Write-Host "DINish Regular LVGL fonts generated successfully."
