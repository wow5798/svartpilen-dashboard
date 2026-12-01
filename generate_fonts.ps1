$ErrorActionPreference = "Stop"

$ProjectRoot = "C:\Projects\svartpilen-dashboard"
$MainDir = Join-Path $ProjectRoot "main"
$FontsDir = Join-Path $ProjectRoot "fonts"
$LatoFont = Join-Path $FontsDir "Lato-Medium.ttf"
$DinishFont = Join-Path $FontsDir "DINish-Bold.ttf"
$DinishLicense = Join-Path $FontsDir "DINish-OFL.txt"
$DinishFontUrl = "https://raw.githubusercontent.com/playbeing/dinish/main/fonts/ttf/DINish/DINish-Bold.ttf"
$DinishLicenseUrl = "https://raw.githubusercontent.com/playbeing/dinish/main/OFL.txt"

if (-not (Test-Path $ProjectRoot)) {
    throw "Project directory not found: $ProjectRoot"
}
if (-not (Test-Path $LatoFont)) {
    throw "Lato font file not found: $LatoFont"
}
if (-not (Get-Command node -ErrorAction SilentlyContinue)) {
    throw "Node.js is required. Install Node.js 20 or later."
}
if (-not (Get-Command npm -ErrorAction SilentlyContinue)) {
    throw "npm is required. Reinstall Node.js with npm."
}

New-Item -ItemType Directory -Force -Path $FontsDir | Out-Null

if (-not (Test-Path $DinishFont)) {
    Write-Host "Downloading DINish Bold..."
    Invoke-WebRequest -Uri $DinishFontUrl -OutFile $DinishFont
}
if (-not (Test-Path $DinishLicense)) {
    Invoke-WebRequest -Uri $DinishLicenseUrl -OutFile $DinishLicense
}

if ((Get-Item $DinishFont).Length -lt 30000) {
    throw "DINish Bold font download is incomplete: $DinishFont"
}

Push-Location $MainDir
try {
    $fonts = @(
        @{ Font = $LatoFont; Size = 40; Name = "lv_font_lato_40"; Output = "font_lato_40.c" },
        @{ Font = $LatoFont; Size = 64; Name = "lv_font_lato_64"; Output = "font_lato_64.c" },
        @{ Font = $LatoFont; Size = 72; Name = "lv_font_lato_72"; Output = "font_lato_72.c" },
        @{ Font = $LatoFont; Size = 80; Name = "lv_font_lato_80"; Output = "font_lato_80.c" },
        @{ Font = $DinishFont; Size = 80; Name = "lv_font_dinish_bold_80"; Output = "font_dinish_bold_80.c" },
        @{ Font = $DinishFont; Size = 88; Name = "lv_font_dinish_bold_88"; Output = "font_dinish_bold_88.c" }
    )

    foreach ($font in $fonts) {
        Write-Host "Generating $($font.Name) ($($font.Size) px)..."
        & npx --yes lv_font_conv --font $font.Font --size $font.Size --bpp 4 --range "0x20-0x7e" --format lvgl --lv-font-name $font.Name --no-compress -o $font.Output
        if ($LASTEXITCODE -ne 0) {
            throw "Font generation failed: $($font.Name)"
        }

        $outputPath = Join-Path $MainDir $font.Output
        $content = [System.IO.File]::ReadAllText($outputPath)
        $content = $content.Replace('#include "lvgl/lvgl.h"', '#include "lvgl.h"')
        [System.IO.File]::WriteAllText($outputPath, $content, [System.Text.UTF8Encoding]::new($false))
    }
}
finally {
    Pop-Location
}

Write-Host "Font generation completed."
