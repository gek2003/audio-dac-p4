# regress_p4i.ps1 — полный регрессионный цикл комплекта v3.12-p4i (Windows, PowerShell)
# Кладётся в корень проекта (рядом с main\ и tools\). Запуск: .\regress_p4i.ps1
$ErrorActionPreference = "Stop"

# --- 0. gcc в PATH (после установки WinLibs через winget) ---
$links = "$env:LOCALAPPDATA\Microsoft\WinGet\Links"
if (Test-Path $links) { $env:Path += ";" + $links }
if (-not (Get-Command gcc -ErrorAction SilentlyContinue)) {
    Write-Error "gcc не найден. Выполните: winget install -e --id BrechtSanders.WinLibs.POSIX.UCRT и откройте новый терминал."
}
gcc --version | Select-Object -First 1

$root = $PSScriptRoot
Push-Location $root
try {
    # --- 1. чистая сборка бенча ---
    Write-Host "=== [1/4] Сборка bench_vu ===" -ForegroundColor Cyan
    gcc -O2 -Wall -Wextra -Imain -Itools/bench_stubs -o bench_vu.exe main/bench_vu_dsd.c main/vu_dsd.c -lm
    if ($LASTEXITCODE -ne 0) { Write-Error "Компиляция завершилась с ошибкой (rc=$LASTEXITCODE)" }
    Write-Host "Сборка чистая, bench_vu.exe готов."

    # --- 2. фикстура: генерация + MD5 ---
    Write-Host "=== [2/4] Фикстура synth_dsd64.dff ===" -ForegroundColor Cyan
    Push-Location "$root\main"
    python gen_synth_dff.py
    if ($LASTEXITCODE -ne 0) { Pop-Location; Write-Error "Генератор упал (rc=$LASTEXITCODE)" }
    certutil -hashfile synth_dsd64.dff MD5 | Select-String "32550d5f71796ae7189759d1fd3c11bf" -Quiet | ForEach-Object {
        if (-not $_) { Pop-Location; Write-Error "MD5 фикстуры НЕ совпал с эталоном 32550d5f71796ae7189759d1fd3c11bf" }
    }
    Write-Host "MD5 фикстуры подтверждён."
    Pop-Location

    # --- 3. selftest SYNTH ---
    Write-Host "=== [3/4] SYNTH-батарея ===" -ForegroundColor Cyan
    .\bench_vu.exe
    if ($LASTEXITCODE -ne 0) { Write-Error "SYNTH-батарея провалена (rc=$LASTEXITCODE)" }

    # --- 4. FILE-батарея на эталоне ---
    Write-Host "=== [4/4] FILE-батарея (эталон) ===" -ForegroundColor Cyan
    .\bench_vu.exe main\synth_dsd64.dff
    if ($LASTEXITCODE -ne 0) { Write-Error "FILE-батарея провалена (rc=$LASTEXITCODE)" }

    Write-Host ""
    Write-Host "=== РЕГРЕСС v3.12-p4i: ВСЁ ЗЕЛЁНОЕ ===" -ForegroundColor Green
}
finally {
    Pop-Location
}
