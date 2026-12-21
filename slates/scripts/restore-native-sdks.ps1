param(
  [Parameter(Mandatory=$true)]
  [ValidateSet('windows-x64', 'linux-x64', 'linux-arm64', 'macos-arm64', 'android-arm64-v8a')]
  [string]$Rid,
  [string]$HostRid,
  [string]$Profile,
  [switch]$HttpExample,
  [switch]$Local
)

$ErrorActionPreference = 'Stop'
$repositoryRoot = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot '../..'))
if ($Local) {
  $localFields = @(
    'SLATE_VERSION', 'VCPKG_CACHE_VERSION', 'SALTS_BASE_VERSION', 'CMETA_VERSION',
    'SALTS_UTILS_VERSION', 'SALTS_CORE_VERSION', 'TOAD_VERSION',
    'VCPKG_CACHE_REPOSITORY_ROOT', 'LLVM_MINGW_ROOT', 'ANDROID_NDK_TOOLCHAIN_DIR'
  )
  if ($HttpExample) { $localFields += @('CHTTP_VERSION', 'TURBODB_VERSION', 'TURBOWASM_VERSION') }
  foreach ($line in Get-Content -LiteralPath (Join-Path $repositoryRoot '.env')) {
    if ($line -match '^([^#=]+)=(.*)$' -and $localFields -contains $Matches[1]) {
      [Environment]::SetEnvironmentVariable($Matches[1], $Matches[2], 'Process')
    }
  }
} elseif (-not $env:GITHUB_ENV -or -not $env:GITHUB_PATH) {
  throw 'GITHUB_ENV and GITHUB_PATH are required in CI'
}

$arguments = @((Join-Path $PSScriptRoot 'restore-native-sdks.py'), '--rid', $Rid)
if ($HostRid) { $arguments += @('--host-rid', $HostRid) }
if ($Profile) { $arguments += @('--profile', $Profile) }
if ($HttpExample) { $arguments += '--http-example' }
$restoredJson = & python @arguments
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
$restored = ($restoredJson -join [Environment]::NewLine) | ConvertFrom-Json -AsHashtable
foreach ($key in $restored.Keys) {
  [Environment]::SetEnvironmentVariable($key, [string]$restored[$key], 'Process')
  if (-not $Local) {
    Add-Content -LiteralPath $env:GITHUB_ENV -Value "$key=$($restored[$key])"
  }
}
$runtimeBins = @(
  (Join-Path $restored['RE2C_ROOT'] 'bin')
  (Join-Path $restored['SALTS_BASE_ROOT'] 'bin')
  (Join-Path $restored['CMETA_ROOT'] 'bin')
  (Join-Path $restored['SALTS_UTILS_ROOT'] 'bin')
  (Join-Path $restored['SALTS_CORE_ROOT'] 'bin')
  (Join-Path $restored['TOAD_ROOT'] 'bin')
)
$env:PATH = ($runtimeBins -join [IO.Path]::PathSeparator) + [IO.Path]::PathSeparator + $env:PATH
if (-not $Local) {
  foreach ($runtimeBin in $runtimeBins) {
    Add-Content -LiteralPath $env:GITHUB_PATH -Value $runtimeBin
  }
}
if ($IsLinux -and $Rid.StartsWith('linux-')) {
  # A Program bundle can place its provider outside the Slate build tree.
  $toadRuntime = Join-Path $restored['TOAD_ROOT'] 'lib'
  $env:LD_LIBRARY_PATH = if ($env:LD_LIBRARY_PATH) {
    $toadRuntime + [IO.Path]::PathSeparator + $env:LD_LIBRARY_PATH
  } else {
    $toadRuntime
  }
  if (-not $Local) {
    Add-Content -LiteralPath $env:GITHUB_ENV -Value "LD_LIBRARY_PATH=$env:LD_LIBRARY_PATH"
  }
}
Write-Host "Restored exact published SDKs for $Rid ($env:VCPKG_TARGET_TRIPLET)"
