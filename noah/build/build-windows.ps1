<#
.SYNOPSIS
  Build any git ref of Sunshine-NOAH on the gaming PC into a portable directory
  D:\sunshine-noah\builds\<build-id>\.

.DESCRIPTION
  - Fetches the fork (origin) and upstream's tags into D:\sunshine-noah\src, checks
    out the resolved commit (detached, clean, submodules at their pinned commits).
  - Configures once per build type into D:\sunshine-noah\cmake-build-<type> (Ninja,
    ccache) and builds only the shipped targets. The web UI (npm ci + vite) is
    rebuilt only when its inputs change.
  - Installs with 'cmake --install --strip' (the layout of upstream's portable ZIP),
    copies any MSYS2 runtime DLL the binaries import, verifies they load without
    MSYS2 on PATH, links 'config' to the stock config directory and writes
    build-info.json.

  The version macros are pinned (BUILD_VERSION=-Version, COMMIT=noah-build) because
  upstream passes them as compile definitions to every source file: a per-commit
  value would force a full rebuild for each commit. The real ref and SHA are in
  build-info.json and in the directory name.

  Holds the 'cpu-heavy' lock while it runs.

.PARAMETER Ref
  Fork branch (noah/main), tag (v2026.914.233613, resolved from upstream) or commit.

.PARAMETER BuildType
  CMake build type. Release (default) gives build id <shortsha>; others append
  '-<type>'.

.EXAMPLE
  powershell -NoProfile -ExecutionPolicy Bypass -File D:\sunshine-noah\bin\build-windows.ps1 -Ref noah/main
#>
[CmdletBinding()]
param(
  [Parameter(Mandatory)][string]$Ref,
  [ValidateSet('Release', 'RelWithDebInfo', 'Debug')][string]$BuildType = 'Release',
  [string]$Version = '2026.914.233613',  # upstream base release of the fork
  [switch]$Tests,                        # also build test_sunshine.exe (in the build tree)
  [switch]$Clean,                        # delete the CMake build tree first
  [switch]$NoCcache,                     # bypass ccache (true cold-build timing)
  [switch]$ForceWeb,                     # rebuild the web UI even if its inputs are unchanged
  [switch]$NoEnetQpc,                    # build ENet's Windows clock as upstream (-DSUNSHINE_NOAH_ENET_QPC=OFF); build id <sha>-noqpc
  [int]$Jobs = 12,
  [int]$LockWaitMinutes = 120,
  [string]$Agent = 'build',
  [string]$OriginUrl = 'https://github.com/S0nrxse/Sunshine.git',
  [string]$UpstreamUrl = 'https://github.com/SunshineStream/Sunshine.git'
)
$ErrorActionPreference = 'Stop'
. "$PSScriptRoot\common.ps1"

$src = Join-Path $NoahRoot 'src'
# Separate trees for -Tests, so alternating agents do not flip BUILD_TESTS and reconfigure.
# Same for -NoEnetQpc, which also gets its own build id, so both clocks of one commit can coexist.
$buildTree = Join-Path $NoahRoot ('cmake-build-' + $BuildType.ToLower() + $(if ($Tests) { '-tests' } else { '' }) + $(if ($NoEnetQpc) { '-noqpc' } else { '' }))
$bash = Join-Path $NoahMsys2 'usr\bin\bash.exe'
if (-not (Test-Path $bash)) { throw "MSYS2 not found at $NoahMsys2; run setup-toolchain.ps1" }
if (-not (Test-Path (Join-Path $NodeDir 'node.exe'))) { throw "Node.js not found at $NodeDir; run setup-toolchain.ps1" }

function ConvertTo-MsysPath([string]$p) { return '/' + $p.Substring(0, 1).ToLower() + ($p.Substring(2) -replace '\\', '/') }
function ConvertTo-CmakePath([string]$p) { return ($p -replace '\\', '/') }

# Deterministic PE timestamps: 'strip' (binutils) stamps the install copy with the
# current time unless SOURCE_DATE_EPOCH is set. Derive it from the pinned version
# (YYYY.MDD.HHMMSS, UTC) so identical code installs byte-identical binaries.
$sourceDateEpoch = 0
if ($Version -match '^(\d{4})\.(\d{1,2})(\d{2})\.(\d{2})(\d{2})(\d{2})$') {
  $d = New-Object DateTime ([int]$Matches[1]), ([int]$Matches[2]), ([int]$Matches[3]), ([int]$Matches[4]), ([int]$Matches[5]), ([int]$Matches[6]), ([DateTimeKind]::Utc)
  $sourceDateEpoch = [int64]($d - (New-Object DateTime 1970, 1, 1, 0, 0, 0, ([DateTimeKind]::Utc))).TotalSeconds
}

$msysSrc = ConvertTo-MsysPath $src
$msysTree = ConvertTo-MsysPath $buildTree
# Shared by every bash step: native Node first, ccache settings, pinned version macros.
$envPrelude = @"
set -euo pipefail
export PATH="$(ConvertTo-MsysPath $NodeDir):`$PATH"
export CCACHE_DIR=/d/sunshine-noah/ccache CCACHE_BASEDIR=D:/sunshine-noah CCACHE_MAXSIZE=25G CCACHE_COMPILERCHECK=content
export CPM_SOURCE_CACHE=D:/sunshine-noah/cpm-cache SOURCE_DATE_EPOCH=$sourceDateEpoch
export BRANCH=noah BUILD_VERSION='$Version' COMMIT=noah-build
$(if ($NoCcache) { 'export CCACHE_DISABLE=1' })
"@

New-Item -ItemType Directory -Force $NoahLogs, $NoahBuilds | Out-Null
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$logFile = Join-Path $NoahLogs "build-$stamp.log"
Start-Transcript -Path $logFile -Append | Out-Null
$t0 = Get-Date
$times = [ordered]@{}
$locked = $false
try {
  $locked = Enter-NoahLock -Name 'cpu-heavy' -Agent $Agent -Purpose "build $Ref ($BuildType)" -WaitMinutes $LockWaitMinutes

  # --- Sources -----------------------------------------------------------------
  $t = Get-Date
  if (-not (Test-Path (Join-Path $src '.git'))) {
    Invoke-Msys2 "git clone --no-checkout '$OriginUrl' '$msysSrc'" | Out-Null
  }
  $git = @"
$envPrelude
cd '$msysSrc'
git config core.autocrlf false
git remote get-url upstream >/dev/null 2>&1 || git remote add upstream '$UpstreamUrl'
git remote set-url origin '$OriginUrl'
git remote set-url upstream '$UpstreamUrl'
t_f=`$SECONDS
git fetch --prune --quiet origin '+refs/heads/*:refs/remotes/origin/*'
git fetch --quiet --no-tags origin '+refs/tags/*:refs/tags/*'
# Upstream tags last, so an upstream release tag always means the upstream commit.
git fetch --quiet --no-tags upstream '+refs/tags/*:refs/tags/*'
echo "fetch: `$(( SECONDS - t_f )) s"
"@
  Invoke-Msys2 $git | Out-Null

  $resolve = @"
cd '$msysSrc'
ref='$Ref'
for kind in branch tag commit; do
  case `$kind in
    branch) cand="refs/remotes/origin/`$ref" ;;
    tag) cand="refs/tags/`$ref" ;;
    commit) cand="`$ref" ;;
  esac
  if sha=`$(git rev-parse --verify --quiet "`$cand^{commit}"); then echo "`$kind `$sha"; exit 0; fi
done
exit 1
"@
  $resolved = (Get-Msys2Output $resolve) -split ' '
  $refKind, $sha = $resolved[0], $resolved[1]
  $shortSha = $sha.Substring(0, 10)
  $buildId = if ($BuildType -eq 'Release') { $shortSha } else { "$shortSha-$($BuildType.ToLower())" }
  if ($NoEnetQpc) { $buildId += '-noqpc' }
  Write-Host "ref '$Ref' -> $refKind $sha (build id $buildId)"

  $checkout = @"
$envPrelude
cd '$msysSrc'
git -c advice.detachedHead=false checkout --quiet --force --detach '$sha'
git clean -ffdq
# Skip the (slow on Windows) submodule pass when every submodule is already at its
# pinned commit; the status check below still catches modified submodule content.
t_sub=`$SECONDS
if git submodule status --recursive | grep -q '^[^ ]'; then
  git submodule sync --quiet --recursive
  git submodule update --init --recursive --force --jobs 8 --filter=blob:none
  git submodule foreach --quiet --recursive 'git clean -ffdq'
  echo "submodules updated in `$(( SECONDS - t_sub )) s"
else
  echo "submodules: all at pinned commits"
fi
dirty=`$(git status --porcelain --ignore-submodules=none)
if [ -n "`$dirty" ]; then echo "source tree not clean after checkout:"; echo "`$dirty"; exit 1; fi
"@
  Invoke-Msys2 $checkout | Out-Null
  $upstreamTagSha = ''
  if ($refKind -eq 'tag') {
    $upstreamTagSha = Get-Msys2Output "cd '$msysSrc'; git ls-remote upstream 'refs/tags/$Ref^{}' 'refs/tags/$Ref' | awk 'END{print `$1}'"
    if ($upstreamTagSha -and $upstreamTagSha -ne $sha) { throw "tag $Ref is $sha here but $upstreamTagSha upstream" }
  }
  $times['fetch_checkout_s'] = [math]::Round(((Get-Date) - $t).TotalSeconds, 1)

  # --- Configure ---------------------------------------------------------------
  $t = Get-Date
  if ($Clean -and (Test-Path $buildTree)) {
    Write-Host "removing $buildTree"
    cmd /c rmdir /s /q "$buildTree"
  }
  $npm = ConvertTo-CmakePath (Join-Path $NodeDir 'npm.cmd')
  $cmakeArgs = @(
    "-DCMAKE_BUILD_TYPE=$BuildType",
    '-DBUILD_DOCS=OFF',
    "-DBUILD_TESTS=$(if ($Tests) { 'ON' } else { 'OFF' })",
    '-DBUILD_WERROR=OFF',
    '-DSUNSHINE_ASSETS_DIR=assets',
    # No MSI: skip WiX, which needs a .NET SDK (the PC has only the runtime).
    '-DDOTNET_EXECUTABLE=OFF',
    '-DCMAKE_C_COMPILER_LAUNCHER=ccache',
    '-DCMAKE_CXX_COMPILER_LAUNCHER=ccache',
    "-DNPM=$npm",
    # Always explicit, so a tree never keeps a previous value in its cache. Refs without the
    # option (the upstream tag, older fork commits) ignore it with a CMake warning.
    "-DSUNSHINE_NOAH_ENET_QPC=$(if ($NoEnetQpc) { 'OFF' } else { 'ON' })"
  )
  $configureKey = ($cmakeArgs + "version=$Version") -join ' '
  $configureStamp = Join-Path $buildTree '.noah-configure'
  $needConfigure = -not (Test-Path (Join-Path $buildTree 'build.ninja')) -or
    -not (Test-Path $configureStamp) -or ((Get-Content -Raw $configureStamp).Trim() -ne $configureKey)
  if ($needConfigure) {
    $quoted = ($cmakeArgs | ForEach-Object { "'$_'" }) -join ' '
    Invoke-Msys2 "$envPrelude`ncmake -S '$msysSrc' -B '$msysTree' -G Ninja $quoted" | Out-Null
    Set-Content -Path $configureStamp -Value $configureKey -Encoding ASCII
  } else {
    Write-Host 'configure: up to date (ninja re-runs CMake itself if CMake files changed)'
  }
  $times['configure_s'] = [math]::Round(((Get-Date) - $t).TotalSeconds, 1)

  # --- Compile -----------------------------------------------------------------
  $t = Get-Date
  $webKey = Get-Msys2Output "cd '$msysSrc'; git rev-parse HEAD:src_assets/common/assets/web HEAD:package.json HEAD:package-lock.json HEAD:vite.config.js | tr '\n' ' '"
  $webStamp = Join-Path $buildTree '.noah-web'
  $webIndex = Join-Path $buildTree 'assets\web\index.html'
  $buildWeb = $ForceWeb -or -not (Test-Path $webIndex) -or -not (Test-Path $webStamp) -or
    ((Get-Content -Raw $webStamp).Trim() -ne $webKey.Trim())
  $targets = @('sunshine', 'sunshinesvc', 'dxgi-info', 'audio-info')
  if ($buildWeb) { $targets += 'web-ui' } else { Write-Host 'web-ui: inputs unchanged, reusing built assets' }
  if ($Tests) { $targets += 'test_sunshine' }
  if (Test-Path $webStamp) { Remove-Item $webStamp }
  Invoke-Msys2 "$envPrelude`nccache -z >/dev/null`nninja -C '$msysTree' -j $Jobs $($targets -join ' ')" | Out-Null
  if ($buildWeb -or (Test-Path $webIndex)) { Set-Content -Path $webStamp -Value $webKey.Trim() -Encoding ASCII }
  $ccacheStats = Get-Msys2Output "$envPrelude`nccache --print-stats 2>/dev/null | grep -E '^(direct_cache_hit|preprocessed_cache_hit|cache_miss)\s' || true"
  $times['compile_s'] = [math]::Round(((Get-Date) - $t).TotalSeconds, 1)

  # --- Install into a portable directory ------------------------------------
  $t = Get-Date
  $final = Join-Path $NoahBuilds $buildId
  $stage = Join-Path $NoahBuilds ".staging-$buildId"
  if (Test-Path $stage) { Remove-NoahBuildDir $stage }
  $msysStage = ConvertTo-MsysPath $stage
  $install = @"
$envPrelude
cmake --install '$msysTree' --prefix '$msysStage' --strip >/dev/null
cd '$msysStage'
# Copy every non-system DLL a binary imports next to that binary.
for exe in sunshine.exe tools/*.exe; do
  dir=`$(dirname "`$exe")
  ldd "`$exe" | awk '`$3 ~ /^\/(ucrt64|usr)\// {print `$3}' | sort -u | while read -r dll; do
    echo "runtime dll: `$dll -> `$dir/"; cp -n "`$dll" "`$dir/"
  done
done
# Verify: every import resolves with MSYS2 off PATH.
bad=0
for exe in sunshine.exe tools/*.exe; do
  out=`$(cd "`$(dirname "`$exe")" && PATH=/c/Windows/System32:/c/Windows /usr/bin/ldd "`$(basename "`$exe")")
  if echo "`$out" | grep -Eq 'not found|=> /(ucrt64|usr)/|\?\?\?'; then echo "unresolved imports in `$exe:"; echo "`$out"; bad=1; fi
done
exit `$bad
"@
  Invoke-Msys2 $install | Out-Null
  foreach ($req in 'sunshine.exe', 'zlib1.dll', 'tools\sunshinesvc.exe', 'assets\web\index.html', 'assets\shaders') {
    if (-not (Test-Path (Join-Path $stage $req))) { throw "portable directory is missing $req" }
  }
  $times['install_s'] = [math]::Round(((Get-Date) - $t).TotalSeconds, 1)

  $gccVersion = Get-Msys2Output 'gcc --version | head -1'
  $cmakeVersion = Get-Msys2Output 'cmake --version | head -1'
  $describe = Get-Msys2Output "cd '$msysSrc'; git describe --tags --always '$sha' 2>/dev/null || true"
  $subject = Get-Msys2Output "cd '$msysSrc'; git log -1 --format=%s '$sha'"
  $times['total_s'] = [math]::Round(((Get-Date) - $t0).TotalSeconds, 1)
  $info = [ordered]@{
    build_id        = $buildId
    ref             = $Ref
    ref_kind        = $refKind
    sha             = $sha
    describe        = $describe
    subject         = $subject
    upstream_tag_sha = $upstreamTagSha
    built_at        = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    build_type      = $BuildType
    version_macro   = $Version
    compiler        = $gccVersion
    cmake           = $cmakeVersion
    node            = (& (Join-Path $NodeDir 'node.exe') --version)
    msys2_installer = $Msys2File
    cmake_args      = $cmakeArgs
    ccache          = $(if ($NoCcache) { 'disabled' } else { ($ccacheStats -split "`n" | ForEach-Object { $_.Trim() }) -join '; ' })
    web_ui_rebuilt  = [bool]$buildWeb
    tests_built     = [bool]$Tests
    timings         = $times
    sha256          = [ordered]@{
      'sunshine.exe'          = (Get-FileHash -Algorithm SHA256 (Join-Path $stage 'sunshine.exe')).Hash.ToLower()
      'tools\sunshinesvc.exe' = (Get-FileHash -Algorithm SHA256 (Join-Path $stage 'tools\sunshinesvc.exe')).Hash.ToLower()
    }
    build_log       = $logFile
  }
  ($info | ConvertTo-Json -Depth 4) | Set-Content -Path (Join-Path $stage 'build-info.json') -Encoding ASCII

  # --- Publish -------------------------------------------------------------------
  if (Test-Path $final) {
    $svc = Get-CimInstance Win32_Service -Filter "Name='$NoahService'" -ErrorAction SilentlyContinue
    if ($svc -and $svc.State -ne 'Stopped' -and $svc.PathName -like "*\builds\$buildId\*") {
      throw "build $buildId is running as $NoahService; switch to stock before rebuilding it"
    }
    Remove-NoahBuildDir $final
  }
  Move-Item -LiteralPath $stage -Destination $final
  # Sunshine's appdata() is <exe dir>\config: share the stock config and state.
  New-Item -ItemType Junction -Path (Join-Path $final 'config') -Target $StockConfig | Out-Null

  Write-Host ($info | ConvertTo-Json -Depth 4)
  Write-Host "BUILD_ID=$buildId"
  Write-Host "BUILD_DIR=$final"
} finally {
  if ($locked) { Exit-NoahLock -Name 'cpu-heavy' -Agent $Agent }
  Stop-Transcript | Out-Null
}
