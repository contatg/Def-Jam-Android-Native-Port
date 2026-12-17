param(
    [switch]$XbeOnly,
    [switch]$FetchDependencies,
    [Parameter(Mandatory = $true)][string]$DataDir,
    [ValidateSet("Debug", "Release")][string]$Variant = "Debug",
    [switch]$Regenerate
)

$ErrorActionPreference = "Stop"
$androidDir = $PSScriptRoot
$repo = (Resolve-Path (Join-Path $androidDir "..")).Path
$extracted = Join-Path $DataDir "extracted"
$xbe = Join-Path $extracted "default.xbe"

if (-not (Test-Path $xbe)) {
    throw "Nao achei $xbe. DataDir deve conter extracted\default.xbe."
}
$verifyArgs = @()
if ($XbeOnly) { $verifyArgs += "--xbe-only" }
python (Join-Path $repo "scripts\verify-dump.py") @verifyArgs $extracted
if ($LASTEXITCODE) { throw "O dump nao corresponde a versao USA suportada." }

$gameLink = Join-Path $repo "game"
if (!$XbeOnly -and -not (Test-Path $gameLink)) {
    New-Item -ItemType Junction -Path $gameLink -Target $extracted | Out-Null
}
$env:DEFJAM_DATA = (Resolve-Path $DataDir).Path

$dispatch = Join-Path $repo "src\recomp\gen\recomp_dispatch.c"
if ($Regenerate -or -not (Test-Path $dispatch)) {
    & (Join-Path $repo "scripts\analyze.ps1") -DataDir $DataDir -XbeOnly:$XbeOnly
    if ($LASTEXITCODE) { throw "A analise falhou." }
    & (Join-Path $repo "scripts\recomp.ps1")
    if ($LASTEXITCODE) { throw "A recompilacao falhou." }
}

# DEFJAM_LANGUAGE37_AFTER_REGEN
& python (Join-Path $repo "scripts\android-subtitles37.py") (Join-Path $repo "src\recomp\gen")
if ($LASTEXITCODE) { throw "A funcao de legendas nao foi reconhecida no codigo gerado; compilacao interrompida." }

# Patch only the player-generated MakeSpace poll backedges after regeneration.
& python (Join-Path $repo "scripts\android-makespace-backoff.py") (Join-Path $repo "src\recomp\gen")
if ($LASTEXITCODE) { throw "MakeSpace source layout unsupported. No generated file was changed; send the patch error." }

# Verify/reapply the optional online update-loop instrumentation after regeneration.
& python (Join-Path $repo "scripts\android-online-batch130.py") (Join-Path $repo "src\recomp\gen")
if ($LASTEXITCODE) { throw "Online batch source layout unsupported. No generated batch patch was written." }

# Replay/audio allocator hooks in the player's own generated sources.
& python (Join-Path $repo "scripts\android-rollback131.py") (Join-Path $repo "src\recomp\gen")
if ($LASTEXITCODE) { throw "Unsupported generated rollback sources. No rollback hooks were written." }
& python (Join-Path $repo "scripts\android-native120140.py") (Join-Path $repo "src\recomp\gen") --remove
if ($LASTEXITCODE) { throw "Unsupported generated frame-clock source; old hook was not removed." }

$requiredFiles = @(
    "vendor\SDL\CMakeLists.txt",
    "vendor\imgui\imgui.cpp",
    "vendor\shaderc\include\shaderc\shaderc.h",
    "vendor\shaderc\lib\arm64-v8a\libshaderc.a"
)
$missing = @($requiredFiles | Where-Object { -not (Test-Path (Join-Path $androidDir $_)) })
if ($missing.Count -gt 0) {
    Write-Host "Preparando dependencias locais (sem git)..."
    & (Join-Path $androidDir "Preparar-Dependencias-Android.ps1")
    if ($LASTEXITCODE) { throw "Falha ao preparar as dependencias Android." }
}
foreach ($required in $requiredFiles) {
    if (-not (Test-Path (Join-Path $androidDir $required))) {
        throw "Dependencia ausente depois da preparacao: android\$required"
    }
}

$ndkVersionFile = Join-Path $androidDir "vendor\.ndk-version"
if (-not (Test-Path $ndkVersionFile)) { throw "Nao achei $ndkVersionFile" }
$ndkVersion = (Get-Content $ndkVersionFile -Raw).Trim()

$task = if ($Variant -eq "Release") { "assembleRelease" } else { "assembleDebug" }
$wrapper = Join-Path $androidDir "gradlew.bat"
Push-Location $androidDir
try {
    if (Test-Path -LiteralPath $wrapper -PathType Leaf) {
        $gradleExecutable142 = $wrapper
    } else {
        $gradleCommand142 = Get-Command gradle -CommandType Application -ErrorAction SilentlyContinue | Select-Object -First 1
        if (!$gradleCommand142) { throw "Gradle nao encontrado. Gere o wrapper uma vez com 'gradle wrapper' ou instale Gradle localmente." }
        $gradleExecutable142 = $gradleCommand142.Source
    }
    $gradleArguments142 = @(
        "--no-daemon", "--max-workers=1",
        "-Dorg.gradle.jvmargs=-Xmx2048m -XX:MaxMetaspaceSize=512m -Dfile.encoding=UTF-8",
        "-PdefjamNdkVersion=$ndkVersion", $task
    )
    if (!$FetchDependencies) { $gradleArguments142 = @("--offline") + $gradleArguments142 }
    $nativeLog142 = Join-Path $repo ("logs\android-build-"+(Get-Date -Format "yyyyMMdd-HHmmss-fff")+".log")
    & (Join-Path $androidDir "Test-NativeBuild142.ps1") -LogDirectory (Join-Path $repo "logs\runner142")
    & (Join-Path $androidDir "Invoke-NativeBuild142.ps1") `
        -Executable $gradleExecutable142 -ArgumentList $gradleArguments142 `
        -WorkingDirectory $androidDir -LogFile $nativeLog142

} finally {
    Pop-Location
}

$name = if ($Variant -eq "Release") { "app-release.apk" } else { "app-debug.apk" }
$apk = Join-Path $androidDir "app\build\outputs\apk\$($Variant.ToLower())\$name"
if (-not (Test-Path $apk)) { throw "Gradle terminou, mas o APK nao foi encontrado em $apk" }
$hash = (Get-FileHash $apk -Algorithm SHA256).Hash
Write-Host "APK: $apk"
Write-Host "SHA256: $hash"
