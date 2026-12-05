# Windows ドライバー管理GUI

`DriverSetup_PX4` は、既存の自己署名済みINF/CATを使うWin32の機器管理ツールです。
通常配布の `Driver` フォルダーにある、OSと同じアーキテクチャのEXEを起動してください。

| OS | 実行ファイル |
|---|---|
| Windows x64 | `DriverSetup_PX4-x64.exe` |
| Windows x86 | `DriverSetup_PX4-x86.exe` |

TVTestのビット数とインストーラーのビット数は独立しています。
ARM64ネイティブ版のGUIは今回のビルド・配布対象外です。

## 操作

接続中の対応機器が、機種・個体ID・サービス・提供元・INFとともに表示されます。
対象を選んで操作すると、変更時にUACで管理者権限を取得し、管理者ウィンドウで対象と操作内容を確認できます。
一覧表示と更新だけでは、証明書やドライバーの登録は変わりません。

右上の表示設定で「システムに従う」「ライト」「ダーク」を選べます。
既定はWindowsのアプリ表示設定に追従し、表示中のテーマ変更にも対応します。
機器一覧・ログ・スクロールバー・確認ダイアログへ同じテーマを適用し、管理者ウィンドウにも選択を引き継ぎます。
表示設定はその起動中に適用され、Windowsのテーマ設定を書き換える必要はありません。

- **インストール**: 既存の共用証明書をLocalMachineのRootとTrustedPublisherへ登録し、対象個体に対応する署名済みINFを適用します。
- **選択先へ戻す**: PCのドライバーストアにある別の互換ドライバーを選択して適用します。純正パッケージがない場合は、先にメーカーのパッケージを導入してください。自前INFとWindows標準の汎用 `winusb.inf` は復元候補から除外されます。
- **アンインストール**: この配布物のINFを使用する選択個体のデバイス登録を削除します。同じINFを使う個体が残る場合は、未接続の個体も含めてパッケージを保持します。未使用のパッケージだけ、強制削除を使わずに削除を試みます。

操作前に、その機器を使用するTVTest・録画アプリを終了してください。
ツールは録画プロセスやDriverHostを強制終了しません。
再起動が必要な場合はログと状態欄に表示されるため、録画予定を確認して再起動してください。
削除後の再接続時にはWindowsがドライバーを再選択するため、純正に戻したい場合は復元操作を使ってください。

他の機種・個体・アプリ署名との共用により、アンインストールで証明書は削除されません。
旧版など、同梱INFとバイト列が異なるパッケージは、このツールの削除対象外です。
USB複合デバイスのRTL2838UHIDIRは `MI_00` のインターフェイスだけが対象です。

## パッケージと実装

GUIはC++17とWindows標準コントロールを使用し、CRTを静的リンクします。
EXE・タイトルバー・タスクバーにはUSBプラグと歯車を組み合わせた専用アイコンを使用します。
アイコンの編集・再生成には `python winusb/tools/generate_driver_setup_icon.py` とPillowを利用できます。通常のビルドは同梱ICOを使うためPillowは不要です。
ダークモードにはdarkmodelib `25298e8a92ed0fac8e17b3e6878df5bbd7a5d699` をUnicode・C++20の独立した静的ライブラリとして組み込みます。
追加DLLや外部のテーマINIは不要です。ライブラリの対応ソースとライセンスは配布物の `Driver/third_party/darkmodelib` にあります。
署名済みINF/CATと既存の公開証明書はEXEのリソースに埋め込まれているため、実行時に別フォルダーのINFを選ぶ必要はありません。
秘密鍵は埋め込み対象外です。

ビルド時に `pkg/signing-tools/verify.ps1` でCAT署名者と全INFの収録ハッシュを検証し、
検証したバイト列から対応機種・完全一致のハードウェアID・SHA256一覧を生成します。
実行時にも内蔵リソースのSHA256を照合し、インストール時は管理者とSYSTEMだけが書き込める新規作業ディレクトリに展開します。
INF/CATの再生成や再署名、OSのTESTモードへの変更は、このツールの処理に含まれません。

導入には `SetupCopyOEMInf`、互換ドライバーの選択、`DiInstallDevice` を使用します。
クラスGUIDの直接書き換えは不要です。
GUIと操作処理を分離し、変更中は再操作・終了を抑止して結果とWindowsのエラーコードをログへ記録します。

## ビルドと検証

Visual Studioのv143 C++ビルド環境、Windows SDK、Python、Windows PowerShell 5.1が必要です。
通常の `winusb/build.ps1` にビルド、読み取り専用テスト、配布物へのコピーを組み込んでいます。
GUIだけのビルドは次のとおりです。

```powershell
msbuild winusb/src/DriverSetup_PX4/DriverSetup_PX4.vcxproj /p:Configuration=Release-static /p:Platform=x64
msbuild winusb/src/DriverSetup_PX4/DriverSetup_PX4.vcxproj /p:Configuration=Release-static /p:Platform=Win32
python -m unittest discover -s winusb/tests -p driver_setup_package_test.py
```

生成されたEXEには次の読み取り専用モードがあります。

```powershell
DriverSetup_PX4-x64.exe --self-test
DriverSetup_PX4-x64.exe --verify-package
DriverSetup_PX4-x64.exe --list
```

`--self-test` はハードウェアIDの部分一致拒否、複合デバイスのインターフェイス分離、
昇格時の引数引用、全埋め込みリソースのハッシュを確認します。
これらのテストは証明書ストア、デバイス登録、ドライバーストアを変更しません。
実機の導入・復元・削除、複数個体、再起動の検証は別途必要です。
