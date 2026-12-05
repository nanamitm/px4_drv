param([string]$SigningPfxPath='', [string]$SigningPasswordEnvironment='', [string]$SigningPasswordFile='', [switch]$RequireSignedApplications, [switch]$UseDriverPublisher)


# CI は Linux で生成した ARC ファームウェアを受け取る。ローカルでも先に生成する。
if (-not (Test-Path -LiteralPath (Join-Path $PSScriptRoot 'build/s1ud/s1ud_j83b.inp') -PathType Leaf)) {
    throw 'Build the PX-S1UD J.83B firmware first; see fwtool/s1ud/README.md.'
}

if ($UseDriverPublisher -and ($SigningPfxPath -or $SigningPasswordEnvironment -or $SigningPasswordFile)) { throw 'UseDriverPublisher cannot be combined with external signing credentials.' }

# helper は通常配布に必須のため、C++ ビルドより前に開発環境の不足を通知する。
if (-not (Get-Command cargo -ErrorAction SilentlyContinue)) {
    throw 'Rust/Cargo is required for the RTL-SDR distribution. Install Rust and run rustup target add i686-pc-windows-msvc x86_64-pc-windows-msvc.'
}

if (-not (Get-Command rustup -ErrorAction SilentlyContinue)) { throw 'rustup is required to prepare both Windows MSVC targets.' }
$rust_targets = @(& rustup target list --installed)
if ($LASTEXITCODE -ne 0) { throw 'Cannot query installed Rust targets.' }
foreach ($rust_target in @('i686-pc-windows-msvc','x86_64-pc-windows-msvc')) {
    if ($rust_target -notin $rust_targets) { throw "Missing Rust target: $rust_target. Run rustup target add $rust_target." }
}

& python (Join-Path $PSScriptRoot 'tools/run_dt295_tests.py')
if ($LASTEXITCODE -ne 0) { throw 'PIX-DT295 offline tests failed.' }
& python -m unittest discover -s (Join-Path $PSScriptRoot 'tests') -p driver_setup_package_test.py
if ($LASTEXITCODE -ne 0) { throw 'Driver setup package tests failed.' }

# カレントディレクトリに移動
if ($MyInvocation.MyCommand.Path -ne $null) {
    $CurrentPath = (Split-Path $MyInvocation.MyCommand.Path -Parent)
} else {
    $CurrentPath = $PSScriptRoot
}
Set-Location $CurrentPath

# コンソールウインドウのサイズを変更
$ErrorActionPreference = 'Stop'  # エラーを確実に catch する
try { (Get-Host).UI.RawUI.BufferSize = New-Object System.Management.Automation.Host.Size(120,25) } catch {}
try { (Get-Host).UI.RawUI.WindowSize = New-Object System.Management.Automation.Host.Size(120,25) } catch {}

# MSBuild のパスを環境変数 PATH に追加
# GitHub Actions では microsoft/setup-msbuild が PATH を設定するため、その設定を優先する
# ローカル環境では Visual Studio のエディション差を吸収するため、vswhere で MSBuild を探索する
# ビルドは PlatformToolset=v143 を明示するため、Visual Studio 2022 以降のうち v143 を x86 と x64 の双方へ導入済みの環境だけを選ぶ
# Visual Studio 2022 と後継版が併存する場合は、v143 の本来の配布元である Visual Studio 2022 を優先する
if ((Get-Command msbuild -ErrorAction SilentlyContinue) -eq $null) {
    $vswhere_path = Join-Path -Path ${env:ProgramFiles(x86)} -ChildPath 'Microsoft Visual Studio\Installer\vswhere.exe'

    if ((Test-Path $vswhere_path) -eq $True) {
        $vs_instances = & $vswhere_path -all -version '17.0' -requires Microsoft.Component.MSBuild -format json | ConvertFrom-Json
        foreach ($vs_instance in @($vs_instances | Sort-Object { [version]$_.installationVersion })) {
            $msbuild_file_path = Join-Path $vs_instance.installationPath 'MSBuild\Current\Bin\MSBuild.exe'
            $v143_paths = @('Win32', 'x64') | ForEach-Object { Join-Path $vs_instance.installationPath "MSBuild\Microsoft\VC\v170\Platforms\$_\PlatformToolsets\v143" }
            if ((Test-Path $msbuild_file_path -PathType Leaf) -and -not ($v143_paths | Where-Object { -not (Test-Path $_ -PathType Container) })) {
                $msbuild_dir_path = Split-Path $msbuild_file_path -Parent
                $env:PATH = "$env:PATH;$msbuild_dir_path"
                break
            }
        }
    }
}

if ((Get-Command msbuild -ErrorAction SilentlyContinue) -eq $null) {
    throw 'MSBuild with the v143 platform toolset (x86 and x64) was not found. Install Visual Studio 2022 or later with MSBuild and the MSVC v143 build tools.'
}

# カタログファイルと INF の不一致をビルド前に検出し、署名対象と異なるドライバーパッケージの生成を防ぐ
& 'pkg/signing-tools/verify.ps1' -DriverPath 'pkg/inf'

# MSBuild を使用してソリューションをビルド
$build_platforms = @('x86', 'x64')
foreach ($build_platform in $build_platforms) {
    msbuild tests/device_identity_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Device identity test build failed ($build_platform)" }
    & "build/$build_platform/Release-static/device_identity_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Device identity test failed ($build_platform)" }
    msbuild tests/backend_power_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Backend power test build failed ($build_platform)" }
    & "build/$build_platform/Release-static/backend_power_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Backend power test failed ($build_platform)" }
    msbuild tests/device_wait_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Device wait test build failed ($build_platform)" }
    & "build/$build_platform/Release-static/device_wait_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Device wait test failed ($build_platform)" }
    msbuild tests/winusb_lifetime_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "WinUSB lifetime test build failed ($build_platform)" }
    & "build/$build_platform/Release-static/winusb_lifetime_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "WinUSB lifetime test failed ($build_platform)" }
    # PX-BCUD の USB 分割境界・I2C 故障注入は実機接続なしで検証する。
    foreach ($bcud_test in @('pxbcud_frontend_test', 'pxbcud_usb_probe', 'pxbcud_live_test', 'pxbcud_usb_diagnostic', 'channel_switch_stress')) {
        msbuild "tests/$bcud_test.vcxproj" /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
        if ($LASTEXITCODE -ne 0) { throw "PX-BCUD test build failed: $bcud_test ($build_platform)" }
    }
    & "build/$build_platform/Release-static/pxbcud_frontend_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "PX-BCUD frontend test failed ($build_platform)" }
    msbuild px4_winusb.sln /t:"Rebuild" /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"

    if ($LASTEXITCODE -ne 0) {
        throw "MSBuild failed. platform: $build_platform"
    }

    # GUI実行ファイルの終了コードを、PowerShellの非同期起動や前のLASTEXITCODEから切り離す。
    $setup_test = Start-Process -FilePath (Resolve-Path "build/$build_platform/Release-static/DriverSetup_PX4-$build_platform.exe") -ArgumentList '--self-test' -Wait -PassThru -NoNewWindow
    if ($setup_test.ExitCode -ne 0) { throw "Driver setup read-only tests failed ($build_platform): $($setup_test.ExitCode)" }

    # Linux 版と WinUSB 版が共有する TS 同期判定を実際の入力値で検証
    msbuild tests/ts_sync_condition_test.vcxproj /t:"Rebuild" /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) {
        throw "TS sync condition test build failed. platform: $build_platform"
    }
    & 'tests/ts_sync_condition_test.ps1' -Platform $build_platform

    # 実機に依存しないカード抜去・再挿入・接触不良の状態遷移を毎回検証
    & "build/$build_platform/Release-static/smart_card_state_test.exe"
    if ($LASTEXITCODE -ne 0) {
        throw "Smart card state test failed. platform: $build_platform"
    }

    # 無入力・送信待機中もストリーム停止要求を回収できることを検証
    msbuild tests/stream_stop_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Stream stop test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/stream_stop_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Stream stop test failed. platform: $build_platform" }

    msbuild tests/stream_epoch_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Stream epoch test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/stream_epoch_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Stream epoch test failed. platform: $build_platform" }

    # 受信バッファが満杯でも、捨てる位置が TS のパケット境界に揃うことを検証
    msbuild tests/stream_overflow_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Stream overflow test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/stream_overflow_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Stream overflow test failed. platform: $build_platform" }

    msbuild tests/pipe_shutdown_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Pipe shutdown test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/pipe_shutdown_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Pipe shutdown test failed. platform: $build_platform" }

    msbuild tests/card_status_wait_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Card status wait test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/card_status_wait_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Card status wait test failed. platform: $build_platform" }

    msbuild tests/card_status_lock_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Card status lock test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/card_status_lock_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Card status lock test failed. platform: $build_platform" }

    # USB の抜き差しでカードと受信機の接続が挿し直した機器へ移ることを、分離した IPC 名の名前付きパイプと模擬の機器で検証
    msbuild tests/card_server_reconnect_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Card server reconnect test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/card_server_reconnect_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Card server reconnect test failed. platform: $build_platform" }

    msbuild tests/bondriver_reconnect_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "BonDriver reconnect test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/bondriver_reconnect_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "BonDriver reconnect test failed. platform: $build_platform" }

    # GV-MVP/XZ3 のカード電源手順と操作14の一括転送の使い方は、実機接続なしで検証する。
    msbuild tests/xz3_card_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "GV-MVP/XZ3 card test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/xz3_card_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "GV-MVP/XZ3 card test failed. platform: $build_platform" }
    msbuild tests/xz3_stream_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "GV-MVP/XZ3 stream test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/xz3_stream_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "GV-MVP/XZ3 stream test failed. platform: $build_platform" }
    # Linux 版と共有する xz3/session.cpp の受信の開始と停止を、EP81 の FIFO を持つ模擬の機器で検証する。
    msbuild tests/xz3_session_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "GV-MVP/XZ3 session test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/xz3_session_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "GV-MVP/XZ3 session test failed. platform: $build_platform" }

    # 選局時の TS バッファ初期化が読み書きと競合しても止まらないことを毎回検証
    & "build/$build_platform/Release-static/ringbuffer_purge_test.exe"
    if ($LASTEXITCODE -ne 0) {
        throw "Ring buffer purge test failed. platform: $build_platform"
    }
    # torneの復調器はホスト内のC++実装。Go不要の模擬試験で状態遷移と境界を検証する。
    msbuild tests/torne_native_frontend_test.vcxproj /t:"Rebuild" /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Native torne frontend test build failed. platform: $build_platform" }
    & "build/$build_platform/Release-static/torne_native_frontend_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Native torne frontend test failed. platform: $build_platform" }
    # Go の模擬バスが作った正解の記録 (tests/data/torne_native) と、生成した C++ の I2C の要求列を Go なしで比べる。
    $torne_trace_dir = "build/torne-native-golden/$build_platform"
    New-Item -ItemType Directory -Force $torne_trace_dir | Out-Null
    & "build/$build_platform/Release-static/torne_native_frontend_test.exe" --golden tests/data/torne_native $torne_trace_dir
    if ($LASTEXITCODE -ne 0) { throw "Native torne frontend golden trace comparison failed. platform: $build_platform" }

    # torne_session_test は Linux 版のデーモンと共有する制御 (torne/session.cpp) を模擬の機器で確かめる。
    foreach ($torne_test in @('torne_foundation_test', 'torne_bootstrap_test', 'torne_session_test')) {
        msbuild "tests/$torne_test.vcxproj" /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
        if ($LASTEXITCODE -ne 0) { throw "Torne test build failed: $torne_test ($build_platform)" }
        & "build/$build_platform/Release-static/$torne_test.exe"
        if ($LASTEXITCODE -ne 0) { throw "Torne test failed: $torne_test ($build_platform)" }
    }

    msbuild tests/ts_continuity_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "TS diagnostic test build failed: $build_platform" }
    & "build/$build_platform/Release-static/ts_continuity_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "TS diagnostic test failed: $build_platform" }

    msbuild tests/siano_frontend_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Siano frontend test build failed: $build_platform" }
    & "build/$build_platform/Release-static/siano_frontend_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Siano frontend test failed: $build_platform" }

    msbuild tests/siano_session_test.vcxproj /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
    if ($LASTEXITCODE -ne 0) { throw "Siano session test build failed: $build_platform" }
    & "build/$build_platform/Release-static/siano_session_test.exe"
    if ($LASTEXITCODE -ne 0) { throw "Siano session test failed: $build_platform" }

    # 実機試験ツールはビルドだけ行い、USB を開く試験は利用者が対象機器を選んで実行する。
    foreach ($siano_tool in @('siano_live_test', 'siano_switch_test')) {
        msbuild "tests/$siano_tool.vcxproj" /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
        if ($LASTEXITCODE -ne 0) { throw "Siano live tool build failed: $siano_tool ($build_platform)" }
    }

    # 共通受信機の変更が RTL-SDR の非同期選局と helper の通信形式を壊していないことを検証
    foreach ($rtl_test in @('receiver_tune_completion_test', 'rtlsdr_protocol_test', 'rtlsdr_session_test')) {
        msbuild "tests/$rtl_test.vcxproj" /p:"Configuration=Release-static;Platform=$build_platform;PlatformToolset=v143"
        if ($LASTEXITCODE -ne 0) { throw "RTL-SDR test build failed: $rtl_test ($build_platform)" }
        & "build/$build_platform/Release-static/$rtl_test.exe"
        if ($LASTEXITCODE -ne 0) { throw "RTL-SDR test failed: $rtl_test ($build_platform)" }
    }

    # 模擬 I2C で ISDB-C・J.83B の設定と失敗時の復帰を検証
    & "build/$build_platform/Release-static/j83b_driver_test.exe"
    if ($LASTEXITCODE -ne 0) {
        throw "J83B driver test failed. platform: $build_platform"
    }

    # 作った TS で、TSMF の TS 番号による選択・ヘッダーのない搬送波の素通し・分割 TLV の自動判定を検証
    & "build/$build_platform/Release-static/tsmf_filter_test.exe"
    if ($LASTEXITCODE -ne 0) {
        throw "TSMF filter test failed. platform: $build_platform"
    }

    # ISDB-C と J.83B の ChSet の列の解釈と不正な行の扱い、配布の ChSet がすべて読めることを検証
    & "build/$build_platform/Release-static/chset_isdbc_test.exe" "pkg/BonDriver_PX4/BonDriver_PX4-C.ChSet.txt" "pkg/BonDriver_PX4/BonDriver_PX4-J83B.ChSet.txt"
    if ($LASTEXITCODE -ne 0) {
        throw "ISDB-C ChSet test failed. platform: $build_platform"
    }
}

# dist/ フォルダにビルドされたファイルをコピー
# フォルダの作成
$distribution_path = [IO.Path]::GetFullPath((Join-Path $PSScriptRoot 'dist'))
if ($distribution_path -ne (Join-Path ([IO.Path]::GetFullPath($PSScriptRoot)) 'dist')) {
    throw 'Unexpected distribution path.'
}
if (Test-Path -LiteralPath $distribution_path) {
    if ((Get-Item -LiteralPath $distribution_path).Attributes -band [IO.FileAttributes]::ReparsePoint) {
        throw 'Refusing to replace a redirected distribution directory.'
    }
    Remove-Item -LiteralPath $distribution_path -Recurse -Force
}
New-Item -ItemType Directory dist/
New-Item -ItemType Directory dist/BonDriver_PX4_32bit
New-Item -ItemType Directory dist/BonDriver_PX4_64bit
New-Item -ItemType Directory dist/BonDriver_PX-MLT_32bit
New-Item -ItemType Directory dist/BonDriver_PX-MLT_64bit
New-Item -ItemType Directory dist/BonDriver_ISDB2056_32bit
New-Item -ItemType Directory dist/BonDriver_ISDB2056_64bit
New-Item -ItemType Directory dist/BonDriver_ISDB2056N_32bit
New-Item -ItemType Directory dist/BonDriver_ISDB2056N_64bit
New-Item -ItemType Directory dist/BonDriver_ISDBT2071_32bit
New-Item -ItemType Directory dist/BonDriver_ISDBT2071_64bit
New-Item -ItemType Directory dist/BonDriver_PX-M1UR_32bit
New-Item -ItemType Directory dist/BonDriver_PX-M1UR_64bit
New-Item -ItemType Directory dist/BonDriver_PX-S1UR_32bit
New-Item -ItemType Directory dist/BonDriver_PX-S1UR_64bit

# BonDriver_PX4_32bit のファイルをコピー
Copy-Item build/x86/Release-static/BonDriver_PX4.dll dist/BonDriver_PX4_32bit/BonDriver_PX4-T.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ini dist/BonDriver_PX4_32bit/BonDriver_PX4-T.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_PX4_32bit/BonDriver_PX4-T.ChSet.txt
Copy-Item build/x86/Release-static/BonDriver_PX4.dll dist/BonDriver_PX4_32bit/BonDriver_PX4-S.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ini dist/BonDriver_PX4_32bit/BonDriver_PX4-S.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt dist/BonDriver_PX4_32bit/BonDriver_PX4-S.ChSet.txt
Copy-Item build/x86/Release-static/DriverHost_PX4.exe dist/BonDriver_PX4_32bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_PX4_32bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_PX4_32bit/it930x-firmware.bin

# BonDriver_PX4_64bit のファイルをコピー
Copy-Item build/x64/Release-static/BonDriver_PX4.dll dist/BonDriver_PX4_64bit/BonDriver_PX4-T.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ini dist/BonDriver_PX4_64bit/BonDriver_PX4-T.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_PX4_64bit/BonDriver_PX4-T.ChSet.txt
Copy-Item build/x64/Release-static/BonDriver_PX4.dll dist/BonDriver_PX4_64bit/BonDriver_PX4-S.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ini dist/BonDriver_PX4_64bit/BonDriver_PX4-S.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt dist/BonDriver_PX4_64bit/BonDriver_PX4-S.ChSet.txt
Copy-Item build/x64/Release-static/DriverHost_PX4.exe dist/BonDriver_PX4_64bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_PX4_64bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_PX4_64bit/it930x-firmware.bin

# BonDriver_PX-MLT_32bit のファイルをコピー
Copy-Item build/x86/Release-static/BonDriver_PX4.dll dist/BonDriver_PX-MLT_32bit/BonDriver_PX-MLT.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_PX-MLT.ini dist/BonDriver_PX-MLT_32bit/BonDriver_PX-MLT.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_PX-MLT_32bit/BonDriver_PX4-T.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt dist/BonDriver_PX-MLT_32bit/BonDriver_PX4-S.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-C.ChSet.txt dist/BonDriver_PX-MLT_32bit/BonDriver_PX4-C.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-J83B.ChSet.txt dist/BonDriver_PX-MLT_32bit/BonDriver_PX4-J83B.ChSet.txt
Copy-Item build/x86/Release-static/DriverHost_PX4.exe dist/BonDriver_PX-MLT_32bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_PX-MLT_32bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_PX-MLT_32bit/it930x-firmware.bin

# BonDriver_PX-MLT_64bit のファイルをコピー
Copy-Item build/x64/Release-static/BonDriver_PX4.dll dist/BonDriver_PX-MLT_64bit/BonDriver_PX-MLT.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_PX-MLT.ini dist/BonDriver_PX-MLT_64bit/BonDriver_PX-MLT.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_PX-MLT_64bit/BonDriver_PX4-T.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt dist/BonDriver_PX-MLT_64bit/BonDriver_PX4-S.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-C.ChSet.txt dist/BonDriver_PX-MLT_64bit/BonDriver_PX4-C.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-J83B.ChSet.txt dist/BonDriver_PX-MLT_64bit/BonDriver_PX4-J83B.ChSet.txt
Copy-Item build/x64/Release-static/DriverHost_PX4.exe dist/BonDriver_PX-MLT_64bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_PX-MLT_64bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_PX-MLT_64bit/it930x-firmware.bin

# BonDriver_ISDB2056_32bit のファイルをコピー
Copy-Item build/x86/Release-static/BonDriver_PX4.dll dist/BonDriver_ISDB2056_32bit/BonDriver_ISDB2056.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_ISDB2056.ini dist/BonDriver_ISDB2056_32bit/BonDriver_ISDB2056.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_ISDB2056_32bit/BonDriver_PX4-T.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt dist/BonDriver_ISDB2056_32bit/BonDriver_PX4-S.ChSet.txt
Copy-Item build/x86/Release-static/DriverHost_PX4.exe dist/BonDriver_ISDB2056_32bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_ISDB2056_32bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_ISDB2056_32bit/it930x-firmware.bin

# BonDriver_ISDB2056_64bit のファイルをコピー
Copy-Item build/x64/Release-static/BonDriver_PX4.dll dist/BonDriver_ISDB2056_64bit/BonDriver_ISDB2056.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_ISDB2056.ini dist/BonDriver_ISDB2056_64bit/BonDriver_ISDB2056.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_ISDB2056_64bit/BonDriver_PX4-T.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt dist/BonDriver_ISDB2056_64bit/BonDriver_PX4-S.ChSet.txt
Copy-Item build/x64/Release-static/DriverHost_PX4.exe dist/BonDriver_ISDB2056_64bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_ISDB2056_64bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_ISDB2056_64bit/it930x-firmware.bin

# BonDriver_ISDB2056N_32bit のファイルをコピー
Copy-Item build/x86/Release-static/BonDriver_PX4.dll dist/BonDriver_ISDB2056N_32bit/BonDriver_ISDB2056N.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_ISDB2056N.ini dist/BonDriver_ISDB2056N_32bit/BonDriver_ISDB2056N.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_ISDB2056N_32bit/BonDriver_PX4-T.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt dist/BonDriver_ISDB2056N_32bit/BonDriver_PX4-S.ChSet.txt
Copy-Item build/x86/Release-static/DriverHost_PX4.exe dist/BonDriver_ISDB2056N_32bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_ISDB2056N_32bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_ISDB2056N_32bit/it930x-firmware.bin

# BonDriver_ISDB2056N_64bit のファイルをコピー
Copy-Item build/x64/Release-static/BonDriver_PX4.dll dist/BonDriver_ISDB2056N_64bit/BonDriver_ISDB2056N.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_ISDB2056N.ini dist/BonDriver_ISDB2056N_64bit/BonDriver_ISDB2056N.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_ISDB2056N_64bit/BonDriver_PX4-T.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt dist/BonDriver_ISDB2056N_64bit/BonDriver_PX4-S.ChSet.txt
Copy-Item build/x64/Release-static/DriverHost_PX4.exe dist/BonDriver_ISDB2056N_64bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_ISDB2056N_64bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_ISDB2056N_64bit/it930x-firmware.bin

# BonDriver_PX-M1UR_32bit のファイルをコピー
Copy-Item build/x86/Release-static/BonDriver_PX4.dll dist/BonDriver_PX-M1UR_32bit/BonDriver_PX-M1UR.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_PX-M1UR.ini dist/BonDriver_PX-M1UR_32bit/BonDriver_PX-M1UR.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_PX-M1UR_32bit/BonDriver_PX4-T.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt dist/BonDriver_PX-M1UR_32bit/BonDriver_PX4-S.ChSet.txt
Copy-Item build/x86/Release-static/DriverHost_PX4.exe dist/BonDriver_PX-M1UR_32bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_PX-M1UR_32bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_PX-M1UR_32bit/it930x-firmware.bin

# BonDriver_PX-M1UR_64bit のファイルをコピー
Copy-Item build/x64/Release-static/BonDriver_PX4.dll dist/BonDriver_PX-M1UR_64bit/BonDriver_PX-M1UR.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_PX-M1UR.ini dist/BonDriver_PX-M1UR_64bit/BonDriver_PX-M1UR.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_PX-M1UR_64bit/BonDriver_PX4-T.ChSet.txt
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt dist/BonDriver_PX-M1UR_64bit/BonDriver_PX4-S.ChSet.txt
Copy-Item build/x64/Release-static/DriverHost_PX4.exe dist/BonDriver_PX-M1UR_64bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_PX-M1UR_64bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_PX-M1UR_64bit/it930x-firmware.bin

# BonDriver_ISDBT2071_32bit のファイルをコピー
Copy-Item build/x86/Release-static/BonDriver_PX4.dll dist/BonDriver_ISDBT2071_32bit/BonDriver_ISDBT2071.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_ISDBT2071.ini dist/BonDriver_ISDBT2071_32bit/BonDriver_ISDBT2071.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_ISDBT2071_32bit/BonDriver_PX4-T.ChSet.txt
Copy-Item build/x86/Release-static/DriverHost_PX4.exe dist/BonDriver_ISDBT2071_32bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_ISDBT2071_32bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_ISDBT2071_32bit/it930x-firmware.bin

# BonDriver_ISDBT2071_64bit のファイルをコピー
Copy-Item build/x64/Release-static/BonDriver_PX4.dll dist/BonDriver_ISDBT2071_64bit/BonDriver_ISDBT2071.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_ISDBT2071.ini dist/BonDriver_ISDBT2071_64bit/BonDriver_ISDBT2071.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_ISDBT2071_64bit/BonDriver_PX4-T.ChSet.txt
Copy-Item build/x64/Release-static/DriverHost_PX4.exe dist/BonDriver_ISDBT2071_64bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_ISDBT2071_64bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_ISDBT2071_64bit/it930x-firmware.bin

# BonDriver_PX-S1UR_32bit のファイルをコピー
Copy-Item build/x86/Release-static/BonDriver_PX4.dll dist/BonDriver_PX-S1UR_32bit/BonDriver_PX-S1UR.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_PX-S1UR.ini dist/BonDriver_PX-S1UR_32bit/BonDriver_PX-S1UR.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_PX-S1UR_32bit/BonDriver_PX4-T.ChSet.txt
Copy-Item build/x86/Release-static/DriverHost_PX4.exe dist/BonDriver_PX-S1UR_32bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_PX-S1UR_32bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_PX-S1UR_32bit/it930x-firmware.bin

# BonDriver_PX-S1UR_64bit のファイルをコピー
Copy-Item build/x64/Release-static/BonDriver_PX4.dll dist/BonDriver_PX-S1UR_64bit/BonDriver_PX-S1UR.dll
Copy-Item pkg/BonDriver_PX4/BonDriver_PX-S1UR.ini dist/BonDriver_PX-S1UR_64bit/BonDriver_PX-S1UR.ini
Copy-Item pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt dist/BonDriver_PX-S1UR_64bit/BonDriver_PX4-T.ChSet.txt
Copy-Item build/x64/Release-static/DriverHost_PX4.exe dist/BonDriver_PX-S1UR_64bit/DriverHost_PX4.exe
Copy-Item pkg/DriverHost_PX4/DriverHost_PX4.ini dist/BonDriver_PX-S1UR_64bit/DriverHost_PX4.ini
Copy-Item pkg/DriverHost_PX4/it930x-firmware.bin dist/BonDriver_PX-S1UR_64bit/it930x-firmware.bin

# XIT-SQR100 は J.83B を ini で有効にできるよう、J.83B の ChSet も同梱する
foreach ($sqr100_arch in @(@('x86', '32bit'), @('x64', '64bit'))) {
    $sqr100_platform = $sqr100_arch[0]
    $sqr100_folder = "dist/BonDriver_XIT-SQR100_$($sqr100_arch[1])"
    New-Item -ItemType Directory -Path $sqr100_folder | Out-Null
    Copy-Item "build/$sqr100_platform/Release-static/BonDriver_PX4.dll" "$sqr100_folder/BonDriver_XIT-SQR100.dll"
    Copy-Item 'pkg/BonDriver_PX4/BonDriver_XIT-SQR100.ini' $sqr100_folder
    Copy-Item 'pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt' $sqr100_folder
    Copy-Item 'pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt' $sqr100_folder
    Copy-Item 'pkg/BonDriver_PX4/BonDriver_PX4-J83B.ChSet.txt' $sqr100_folder
    Copy-Item "build/$sqr100_platform/Release-static/DriverHost_PX4.exe" $sqr100_folder
    Copy-Item 'pkg/DriverHost_PX4/DriverHost_PX4.ini' $sqr100_folder
    Copy-Item 'pkg/DriverHost_PX4/it930x-firmware.bin' $sqr100_folder
}

# PX-BCUD も通常配布へ含める。給電非対応と世代付き TS 配信の設定を同梱する。
foreach ($bcud_arch in @(@('x86', '32bit'), @('x64', '64bit'))) {
    $bcud_platform = $bcud_arch[0]
    $bcud_folder = "dist/BonDriver_PX-BCUD_$($bcud_arch[1])"
    New-Item -ItemType Directory -Path $bcud_folder | Out-Null
    Copy-Item "build/$bcud_platform/Release-static/BonDriver_PX4.dll" "$bcud_folder/BonDriver_PX-BCUD.dll"
    Copy-Item "build/$bcud_platform/Release-static/DriverHost_PX4.exe" $bcud_folder
    Copy-Item 'pkg/BonDriver_PX4/BonDriver_PX-BCUD.ini' $bcud_folder
    Copy-Item 'pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt' $bcud_folder
    Copy-Item 'pkg/DriverHost_PX4/DriverHost_PX4.ini' $bcud_folder
    Copy-Item '../docs/px-bcud-winusb.md' "$bcud_folder/README.md"
    Copy-Item '../LICENSE' $bcud_folder
}

# XZ3の選局と受信に使うファームウェアは共通DriverHostに内蔵される。
foreach ($xz3_arch in @(@('x86', '32bit'), @('x64', '64bit'))) {
    $xz3_platform = $xz3_arch[0]
    $xz3_folder = "dist/BonDriver_XZ3_$($xz3_arch[1])"
    New-Item -ItemType Directory -Path $xz3_folder | Out-Null
    Copy-Item "build/$xz3_platform/Release-static/BonDriver_PX4.dll" "$xz3_folder/BonDriver_XZ3.dll"
    Copy-Item "build/$xz3_platform/Release-static/DriverHost_PX4.exe" $xz3_folder
    Copy-Item 'pkg/BonDriver_PX4/BonDriver_XZ3.ini' $xz3_folder
    Copy-Item 'pkg/BonDriver_PX4/BonDriver_PX4-T.ChSet.txt' $xz3_folder
    Copy-Item 'pkg/BonDriver_PX4/BonDriver_PX4-S.ChSet.txt' $xz3_folder
    Copy-Item 'pkg/DriverHost_PX4/DriverHost_PX4.ini' $xz3_folder
    Copy-Item 'pkg/DriverHost_PX4/it930x-firmware.bin' $xz3_folder
    Copy-Item 'docs/gv-mvp-xz3.md' "$xz3_folder/README.md"
    Copy-Item '../LICENSE' $xz3_folder
}

# 各 BonDriver と同じビット数の WinSCard.dll を配置
# WinUSB 版の全対応機種で内蔵カードリーダーを利用できる
Get-ChildItem dist/ -Directory -Filter 'BonDriver_*' | ForEach-Object {
    $win_scard_platform = if ($_.Name.EndsWith('_32bit')) { 'x86' } else { 'x64' }
    Copy-Item "build/$win_scard_platform/Release-static/WinSCard.dll" $_.FullName
}

# CECH-ZD1J用配布物と共通ライセンス文書を配置する。
python tools/package_torne.py
if ($LASTEXITCODE -ne 0) {
    throw 'Torne packaging failed.'
}

# inf ファイルをコピー
Copy-Item -Recurse pkg/inf/ dist/Driver
foreach ($setup_arch in @('x86', 'x64')) {
    Copy-Item "build/$setup_arch/Release-static/DriverSetup_PX4-$setup_arch.exe" dist/Driver/
}
Copy-Item docs/driver-setup.md dist/Driver/README.md
# 静的リンクするdarkmodelibのライセンスと対応ソースを同梱する。
New-Item -ItemType Directory -Path dist/Driver/third_party -Force | Out-Null
Copy-Item -Recurse third_party/darkmodelib dist/Driver/third_party/

# コピー後の最終配布物も再度検査
& 'pkg/signing-tools/verify.ps1' -DriverPath 'dist/Driver'

python tools/check_pxbcud_package.py
if ($LASTEXITCODE -ne 0) { throw 'PX-BCUD package check failed.' }
python tests/pxbcud_package_test.py
if ($LASTEXITCODE -ne 0) { throw 'PX-BCUD package validation regression failed.' }

& (Join-Path $PSScriptRoot 'tests/distribution_archive_test.ps1')

# 共通 DLL/EXE の生成後に helper・依存 DLL・対応ソースを32bit/64bit配布へ追加する。
foreach ($runtime_architecture in @('x86', 'x64')) {
    # VsDevCmd が追加する PATH/INCLUDE/LIB を次の architecture へ持ち越さない。
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'tools/rtlsdr/build-bondriver.ps1') -SkipNativeBuild -Architecture $runtime_architecture
    if ($LASTEXITCODE -ne 0) { throw "RTL-SDR runtime packaging failed ($runtime_architecture)" }
}
& python (Join-Path $PSScriptRoot 'tools/check_rtlsdr_package.py')
if ($LASTEXITCODE -ne 0) { throw 'RTL-SDR package validation failed.' }
& python (Join-Path $PSScriptRoot 'tests/rtlsdr_package_test.py')
if ($LASTEXITCODE -ne 0) { throw 'RTL-SDR package regression tests failed.' }

# RSP1 互換機 (MSi2500) の実験的な対応。helper の自動試験とビルド、対応ソースを含む配布物を作る。
foreach ($runtime_architecture in @('x86', 'x64')) {
    # VsDevCmd が追加する PATH/INCLUDE/LIB を次の architecture へ持ち越さない。
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'tools/msi2500/build-bondriver.ps1') -SkipNativeBuild -Architecture $runtime_architecture
    if ($LASTEXITCODE -ne 0) { throw "MSi2500 packaging failed ($runtime_architecture)" }
}
& python (Join-Path $PSScriptRoot 'tools/check_msi2500_package.py')
if ($LASTEXITCODE -ne 0) { throw 'MSi2500 package validation failed.' }

# 共通ホストの全配置先へ Siano firmware とライセンスを同梱する。
& python (Join-Path $PSScriptRoot 'tools/package_siano.py')
if ($LASTEXITCODE -ne 0) { throw 'PX-S1UD packaging failed.' }
& python (Join-Path $PSScriptRoot 'tools/check_siano_package.py')
if ($LASTEXITCODE -ne 0) { throw 'PX-S1UD package check failed.' }
& python (Join-Path $PSScriptRoot 'tests/siano_package_test.py')
if ($LASTEXITCODE -ne 0) { throw 'PX-S1UD package regression failed.' }

& python (Join-Path $PSScriptRoot 'tools/package_dt295.py')
if ($LASTEXITCODE -ne 0) { throw 'PIX-DT295 packaging failed.' }
& python (Join-Path $PSScriptRoot 'tools/check_dt295_package.py')
if ($LASTEXITCODE -ne 0) { throw 'PIX-DT295 package check failed.' }

& python (Join-Path $PSScriptRoot 'tools/check_xz3_package.py')
if ($LASTEXITCODE -ne 0) { throw 'GV-MVP/XZ3 package check failed.' }

# キーを持たないセクションは以前の DriverHost_PX4 と BonDriver_PX4 で設定全体の読み込みを失敗させ、機器定義が消えるため配布しない
& python (Join-Path $PSScriptRoot 'tests/ini_sections_test.py')
if ($LASTEXITCODE -ne 0) { throw 'INI section check regression failed.' }
& python (Join-Path $PSScriptRoot 'tools/check_ini_sections.py')
if ($LASTEXITCODE -ne 0) { throw 'Key-less INI section found in the distribution.' }

# アプリ署名も CAT と同じ上流の署名者へ固定する。通常の開発ビルドは従来どおり
# 署名キー不要とし、配布用途では検証に成功した成果物だけを渡す。
if ($SigningPfxPath -or $UseDriverPublisher) {
    $sign_arguments = @('-NoProfile','-ExecutionPolicy','Bypass','-File',(Join-Path $PSScriptRoot 'tools/sign-applications.ps1'))
    if ($UseDriverPublisher) { $sign_arguments += '-UseDriverPublisher' } else { $sign_arguments += @('-PfxPath',$SigningPfxPath) }
    if ($SigningPasswordEnvironment) { $sign_arguments += @('-PasswordEnvironment',$SigningPasswordEnvironment) }
    if ($SigningPasswordFile) { $sign_arguments += @('-PasswordFile',$SigningPasswordFile) }
    & powershell.exe @sign_arguments
    if ($LASTEXITCODE -ne 0) { throw 'Application signing failed.' }
}
if ($RequireSignedApplications -or $SigningPfxPath -or $UseDriverPublisher) {
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File tools/verify-applications.ps1
    if ($LASTEXITCODE -ne 0) { throw 'Application signature verification failed.' }
    & powershell.exe -NoProfile -ExecutionPolicy Bypass -File tests/driver_setup_signature_test.ps1
    if ($LASTEXITCODE -ne 0) { throw 'Driver setup signature tests failed.' }
}

Write-Host '    '
Write-Host '    '
Write-Host '    BonDriver のビルドとパッケージングを完了しました。'
Write-Host '    ビルドしたファイルは dist/ フォルダに配置されています。'
Write-Host '    '
Start-Sleep -Seconds 5
