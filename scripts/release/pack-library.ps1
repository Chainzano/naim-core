#Requires -Version 7.0
param(
  [Parameter(Mandatory)] [string] $Build,
  [Parameter(Mandatory)] [string] $Destination
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path "$PSScriptRoot/../..").Path
$buildPath = (Resolve-Path -LiteralPath $Build).Path
$cache = Get-Content -LiteralPath "$buildPath/CMakeCache.txt"

function Get-BuildValue([string] $Name) {
  $line = $cache | Where-Object { $_ -match "^${Name}:[^=]+=" } | Select-Object -First 1
  if (!$line) { throw "Missing $Name in the CMake cache" }
  return $line.Split('=', 2)[1]
}

function Get-Revision([string] $Directory) {
  $revision = git -C $Directory rev-parse HEAD
  if ($LASTEXITCODE -ne 0) { throw "Cannot read the revision of $Directory" }
  return $revision
}

$triplet = Get-BuildValue VCPKG_TARGET_TRIPLET
if ($triplet -ne 'x64-windows' -or (Get-BuildValue CMAKE_BUILD_TYPE) -ne 'Release') {
  throw 'Use the windows-x64 Release preset'
}
if ((Resolve-Path (Get-BuildValue CMAKE_HOME_DIRECTORY)).Path -ne $root) {
  throw 'Use the source checkout that configured the build'
}
$installed = Get-BuildValue VCPKG_INSTALLED_DIR
$toolchain = Get-BuildValue CMAKE_TOOLCHAIN_FILE
$vcpkg = (Resolve-Path "$(Split-Path $toolchain)/../..").Path
$metadata = [ordered]@{
  commit = Get-Revision $root
  branch = git -C $root rev-parse --abbrev-ref HEAD
  origin = 'local'
  version = Get-BuildValue CMAKE_PROJECT_VERSION
  backend = (Get-Content -LiteralPath "$buildPath/naim-runtime-backend.txt" -Raw).Trim()
  compiler = (Get-Item -LiteralPath (Get-BuildValue CMAKE_CXX_COMPILER)).VersionInfo.ProductVersion
  triplet = $triplet
  vcpkg_commit = Get-Revision $vcpkg
}
if (Test-Path -LiteralPath $Destination) { throw "Destination already exists: $Destination" }
$package = (New-Item -ItemType Directory -Path $Destination).FullName
cmake --install $buildPath --component Naim --prefix "$package/naim"
if ($LASTEXITCODE -ne 0) { throw 'SDK installation failed' }
New-Item -ItemType Directory -Path "$package/vcpkg/installed", "$package/vcpkg/scripts" | Out-Null
Copy-Item -LiteralPath "$vcpkg/scripts/buildsystems" -Destination "$package/vcpkg/scripts" -Recurse
Copy-Item -LiteralPath "$vcpkg/.vcpkg-root", "$vcpkg/LICENSE.txt" -Destination "$package/vcpkg"
# Debug import files refer to libraries that do not ship with the Release SDK.
robocopy "$installed/$triplet" "$package/vcpkg/installed/$triplet" /E /XD debug /XF '*-debug.cmake' '*.pdb' /R:1 /W:1 /NFL /NDL /NJH /NJS | Out-Null
if ($LASTEXITCODE -ge 8) { throw 'Cannot copy the vcpkg packages' }
$metadata | ConvertTo-Json | Set-Content -LiteralPath "$package/library.json" -Encoding utf8NoBOM
exit 0
