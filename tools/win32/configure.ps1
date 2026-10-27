Set-PsDebug -Trace 1

if (-not (Test-Path env:ICINGA2_BUILDPATH)) {
  $env:ICINGA2_BUILDPATH = '.\build'
}

if (-not (Test-Path env:CMAKE_BUILD_TYPE)) {
  $env:CMAKE_BUILD_TYPE = 'RelWithDebInfo'
}
if (-not (Test-Path env:CMAKE_UNITY_BUILD)) {
  $env:CMAKE_UNITY_BUILD = 'TRUE'
}
if (-not (Test-Path env:CMAKE_UNITY_BUILD_BATCH_SIZE)) {
  $env:CMAKE_UNITY_BUILD_BATCH_SIZE = '20'
}
if (-not (Test-Path "$env:ICINGA2_BUILDPATH")) {
  mkdir "$env:ICINGA2_BUILDPATH" | out-null
}
if (-not (Test-Path env:CMAKE_PATH)) {
  $env:CMAKE_PATH = 'C:\Program Files\CMake\bin'
}
if (-not ($env:PATH -contains $env:CMAKE_PATH)) {
  $env:PATH = $env:CMAKE_PATH + ';' + $env:PATH
}
if (-not (Test-Path env:CMAKE_GENERATOR)) {
  $env:CMAKE_GENERATOR = 'Visual Studio 17 2022'
}
if (-not (Test-Path env:BITS)) {
  $env:BITS = 64
}
if (-not (Test-Path env:CMAKE_GENERATOR_PLATFORM)) {
  if ($env:BITS -eq 32) {
    $env:CMAKE_GENERATOR_PLATFORM = 'Win32'
  } else {
    $env:CMAKE_GENERATOR_PLATFORM = 'x64'
  }
}
if (-not (Test-Path env:CMAKE_ARGS)) {
  $env:CMAKE_ARGS = '[]'
}
if (-not (Test-Path env:OPENSSL_ROOT_DIR)) {
  $env:OPENSSL_ROOT_DIR = "c:\local\OpenSSL_3_5_10-Win${env:BITS}"
}
if (-not (Test-Path env:BOOST_ROOT)) {
  $env:BOOST_ROOT = "c:\local\boost_1_92_0-Win${env:BITS}"
}
if (-not (Test-Path env:BOOST_LIBRARYDIR)) {
  $env:BOOST_LIBRARYDIR = "c:\local\boost_1_92_0-Win${env:BITS}\lib${env:BITS}-msvc-14.3"
}
if (-not (Test-Path env:FLEX_BINARY)) {
  $env:FLEX_BINARY = 'C:\ProgramData\chocolatey\bin\win_flex.exe'
}
if (-not (Test-Path env:BISON_BINARY)) {
  $env:BISON_BINARY = 'C:\ProgramData\chocolatey\bin\win_bison.exe'
}

$sourcePath = Get-Location

cd "$env:ICINGA2_BUILDPATH"

#-DCMAKE_INSTALL_PREFIX="C:\Program Files\Icinga2" `

# Invalidate cache in case something in the build environment changed
if (Test-Path CMakeCache.txt) {
  Remove-Item -Force CMakeCache.txt | Out-Null
}

& cmake.exe "$sourcePath" `
  -DCMAKE_BUILD_TYPE="$env:CMAKE_BUILD_TYPE" `
  -DCMAKE_UNITY_BUILD="$env:CMAKE_UNITY_BUILD" `
  -DCMAKE_UNITY_BUILD_BATCH_SIZE="$env:CMAKE_UNITY_BUILD_BATCH_SIZE" `
  -G "$env:CMAKE_GENERATOR" -A "$env:CMAKE_GENERATOR_PLATFORM" -DCPACK_GENERATOR=WIX `
  -DOPENSSL_ROOT_DIR="$env:OPENSSL_ROOT_DIR" `
  -DBOOST_LIBRARYDIR="$env:BOOST_LIBRARYDIR" `
  -DBOOST_INCLUDEDIR="$env:BOOST_ROOT" `
  -DFLEX_EXECUTABLE="$env:FLEX_BINARY" `
  -DBISON_EXECUTABLE="$env:BISON_BINARY" `
  $(ConvertFrom-Json -InputObject "$env:CMAKE_ARGS")

cd "$sourcePath"

if ($lastexitcode -ne 0) {
  exit $lastexitcode
}
