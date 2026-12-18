param(
    [string]$SDLZip,
    [string]$ImGuiZip,
    [string]$NdkVersion
)

$ErrorActionPreference = "Stop"
$androidDir = $PSScriptRoot
$vendor = Join-Path $androidDir "vendor"
$packages = Join-Path $vendor "packages"
New-Item -ItemType Directory -Force -Path $vendor, $packages | Out-Null

function Install-ZipSource {
    param(
        [string]$Name,
        [string]$ZipPath,
        [string]$Url,
        [string]$Marker
    )
    $target = Join-Path $vendor $Name
    if (Test-Path (Join-Path $target $Marker)) { return }
    if (-not $ZipPath) {
        $ZipPath = Join-Path $packages "$Name.zip"
        if (-not (Test-Path $ZipPath)) {
            Write-Host "Baixando $Name (ZIP, sem git)..."
            Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile $ZipPath
        }
    }
    $ZipPath = (Resolve-Path $ZipPath).Path
    $temp = Join-Path $env:TEMP ("defjam-" + $Name + "-" + [guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Path $temp | Out-Null
    try {
        Expand-Archive -Path $ZipPath -DestinationPath $temp -Force
        $source = Get-ChildItem -Path $temp -Directory | Where-Object {
            Test-Path (Join-Path $_.FullName $Marker)
        } | Select-Object -First 1
        if (-not $source) { throw "$Name ZIP invalido: nao achei $Marker" }
        if (Test-Path $target) { Remove-Item -Recurse -Force $target }
        Move-Item -Path $source.FullName -Destination $target
    } finally {
        if (Test-Path $temp) { Remove-Item -Recurse -Force $temp }
    }
}

Install-ZipSource -Name "SDL" -ZipPath $SDLZip `
    -Url "https://github.com/libsdl-org/SDL/archive/refs/tags/release-3.4.16.zip" `
    -Marker "CMakeLists.txt"
Install-ZipSource -Name "imgui" -ZipPath $ImGuiZip `
    -Url "https://github.com/ocornut/imgui/archive/refs/tags/v1.92.9b.zip" `
    -Marker "imgui.cpp"

if ($env:ANDROID_SDK_ROOT) {
    $sdk = $env:ANDROID_SDK_ROOT
} elseif ($env:ANDROID_HOME) {
    $sdk = $env:ANDROID_HOME
} else {
    $sdk = Join-Path $env:LOCALAPPDATA "Android\Sdk"
}
$ndkRoot = Join-Path $sdk "ndk"
if (-not (Test-Path $ndkRoot)) { throw "NDK nao encontrado em $ndkRoot" }
if ($NdkVersion) {
    $ndk = Join-Path $ndkRoot $NdkVersion
} else {
    $ndk = Get-ChildItem -Path $ndkRoot -Directory | Where-Object {
        Test-Path (Join-Path $_.FullName "sources\third_party\shaderc\Android.mk")
    } | Sort-Object {
        try { [version]$_.Name } catch { [version]"0.0" }
    } -Descending | Select-Object -First 1 -ExpandProperty FullName
}
if (-not $ndk -or -not (Test-Path (Join-Path $ndk "ndk-build.cmd"))) {
    throw "NDK valido nao encontrado. Instale um NDK pelo Android Studio."
}
$NdkVersion = Split-Path $ndk -Leaf
$shaderSource = Join-Path $ndk "sources\third_party\shaderc"
$androidMk = Join-Path $shaderSource "Android.mk"
if (-not (Test-Path $androidMk)) {
    throw "Este NDK nao contem sources\third_party\shaderc. Instale NDK 27.2 ou 28.2."
}

$shaderTarget = Join-Path $vendor "shaderc"
$shaderLib = Join-Path $shaderTarget "lib\arm64-v8a\libshaderc.a"
if (-not (Test-Path $shaderLib)) {
    $header = Get-ChildItem -LiteralPath $shaderSource -Recurse -File -Filter "shaderc.h" |
        Where-Object { $_.Directory.Name -eq "shaderc" -and (Test-Path (Join-Path $_.Directory.FullName "shaderc.hpp")) } |
        Sort-Object { $_.FullName.Length } | Select-Object -First 1
    if (!$header) { throw "shaderc.h and shaderc.hpp missing under $shaderSource" }
    $builtInclude = $header.Directory.FullName
    Write-Host "Shaderc headers: $builtInclude"
    Write-Host "Compilando shaderc arm64 a partir do NDK $NdkVersion..."
    Push-Location $shaderSource
    try {
        $jobs = [Math]::Max(1, [Environment]::ProcessorCount)
        # Windows cmd echo can preserve literal quotes in the NDK MRI script.
        $modules = "glslang OGLCompiler OSDependent shaderc shaderc_util SPIRV HLSL SPIRV-Tools SPIRV-Tools-opt".Split(" ")
        $targets = @($modules | ForEach-Object { "obj/local/arm64-v8a/lib$($_).a" })
        & (Join-Path $ndk "ndk-build.cmd") "NDK_PROJECT_PATH=." `
            "APP_BUILD_SCRIPT=Android.mk" "APP_STL:=c++_shared" `
            "APP_ABI=arm64-v8a" "APP_PLATFORM=android-29" `
            @targets "-j$jobs"
        if ($LASTEXITCODE) { throw "ndk-build do shaderc falhou." }
        $archiver = Join-Path $ndk "toolchains/llvm/prebuilt/windows-x86_64/bin/llvm-ar.exe"
        $combine = @'
import pathlib, subprocess, sys
root = pathlib.Path("obj/local/arm64-v8a")
names = "glslang OGLCompiler OSDependent shaderc shaderc_util SPIRV HLSL SPIRV-Tools SPIRV-Tools-opt".split()
files = [root / ("lib" + name + ".a") for name in names]
for src in files:
    if not src.is_file() or src.stat().st_size < 8:
        raise SystemExit("Missing NDK output: " + str(src))
out = root / "libshaderc_combined.a"
out.unlink(missing_ok=True)
commands = ["CREATE " + out.as_posix()] + ["ADDLIB " + f.as_posix() for f in files] + ["SAVE", "END", ""]
ar = sys.argv[1]
subprocess.run([ar, "-M"], input="\n".join(commands).encode("ascii"), check=True)
def count(lib):
    return len(subprocess.check_output([ar, "t", str(lib)]).splitlines())
if not count(out) or count(out) != sum(map(count, files)):
    raise SystemExit("Incomplete combined shaderc archive")
print("Validated shaderc archive:", count(out), "members")
'@
        $combine | python - $archiver
        if ($LASTEXITCODE) { throw "Falha ao combinar os arquivos do shaderc." }
    } finally {
        Pop-Location
    }
    $builtLib = Join-Path $shaderSource "obj/local/arm64-v8a/libshaderc_combined.a"
    if (-not (Test-Path $builtLib)) { throw "shaderc compilou, mas nao achei $builtLib" }
    if (-not (Test-Path (Join-Path $builtInclude "shaderc.h"))) { throw "Headers do shaderc nao encontrados." }
    New-Item -ItemType Directory -Force -Path (Split-Path $shaderLib), (Join-Path $shaderTarget "include") | Out-Null
    Copy-Item $builtLib $shaderLib -Force
    Copy-Item $builtInclude (Join-Path $shaderTarget "include") -Recurse -Force
}

Set-Content -Path (Join-Path $vendor ".ndk-version") -Value $NdkVersion -NoNewline
Write-Host "OK: SDL, ImGui e shaderc locais prontos. NDK $NdkVersion"
