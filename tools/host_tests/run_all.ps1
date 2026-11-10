# =============================================================================
# tools/host_tests/run_all.ps1 - Compiles and runs all host tests
# =============================================================================

$ErrorActionPreference = "Stop"
Push-Location $PSScriptRoot

try {
    $cc = if ($env:CC) { $env:CC } else { "gcc" }
    # Must match the version pinned in main/idf_component.yml.
    $cjsonTag = "v1.7.19"
    $cjsonDir = "external/cJSON"

    # Download cJSON on first run
    if (-not (Test-Path "$cjsonDir/cJSON.c")) {
        Write-Host "[setup] Downloading cJSON $cjsonTag..."
        New-Item -ItemType Directory -Force -Path external | Out-Null

        $git = Get-Command git -ErrorAction SilentlyContinue
        if ($git) {
            git clone --depth 1 --branch $cjsonTag https://github.com/DaveGamble/cJSON.git $cjsonDir
        } else {
            New-Item -ItemType Directory -Force -Path $cjsonDir | Out-Null
            Invoke-WebRequest -Uri "https://raw.githubusercontent.com/DaveGamble/cJSON/$cjsonTag/cJSON.c" -OutFile "$cjsonDir/cJSON.c"
            Invoke-WebRequest -Uri "https://raw.githubusercontent.com/DaveGamble/cJSON/$cjsonTag/cJSON.h" -OutFile "$cjsonDir/cJSON.h"
        }
        Write-Host "[setup] cJSON ready in $cjsonDir/"
    }

    # Keep each -I flag and its value as a single token so the shape
    # matches what GCC/clang expect.
    $cflags = @(
        "-Wall", "-Wextra", "-std=c11", "-O2",
        "-I../../main", "-Imocks", "-I$cjsonDir"
    )

    New-Item -ItemType Directory -Force -Path build | Out-Null

    $pass = 0
    $fail = 0
    $failedTests = @()

    Get-ChildItem test_*.c | ForEach-Object {
        $src  = $_.FullName
        $name = $_.BaseName
        $exe  = "build/$name.exe"

        Write-Host ""
        Write-Host "============================================================"
        Write-Host " Compiling: $name"
        Write-Host "============================================================"

        & $cc @cflags $src "mocks/mock_esp_err.c" "$cjsonDir/cJSON.c" -o $exe
        if ($LASTEXITCODE -ne 0) {
            Write-Host "  [ERROR] Compilation failed: $name"
            $script:fail++
            $script:failedTests += "$name (compilation)"
            return
        }

        & $exe
        if ($LASTEXITCODE -eq 0) {
            $script:pass++
        } else {
            $script:fail++
            $script:failedTests += $name
        }
    }

    Write-Host ""
    Write-Host "============================================================"
    Write-Host " SUMMARY: $pass passed, $fail failed"
    Write-Host "============================================================"

    if ($fail -gt 0) {
        $failedTests | ForEach-Object { Write-Host "  [FAIL] $_" }
        exit 1
    }

    # Explicit success exit so the code does not depend on the last
    # command's $LASTEXITCODE.
    exit 0
} finally {
    Pop-Location
}