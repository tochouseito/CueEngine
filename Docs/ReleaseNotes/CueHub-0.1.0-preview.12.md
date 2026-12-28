# CueHub 0.1.0-preview.12

[CueEngine Preview 61](https://github.com/tochouseito/CueEngine/releases/tag/engine-v0.1.0-preview.61) で新規プロジェクトを作成できるようになりました。Hub はスクリプト方式の指定を省き、選択した SDK の既定値を使います。

## 新規プロジェクトの作成

1. Hub の設定で「Preview を表示・更新候補に含める」を有効にし、インストール画面から CueEngine `0.1.0-preview.61` を導入します。
2. 「プロジェクト」から「新しいプロジェクト」を開き、「使用する Engine」で `0.1.0-preview.61` を選びます。
3. プロジェクト名、アプリ識別名、保存先の親フォルダを入力して「作成」を押します。

作成されたプロジェクトには `scriptMode=cue-runtime` が記録され、`Assets/Source/EmptyBehaviour.cs` が生成されます。

## 既存プロジェクト

Hub を更新しても、既存プロジェクトの SDK やスクリプト方式は変わりません。旧 C++ プロジェクトを CueRuntime へ移行する場合は、旧 SDK とプロジェクトのバックアップを残し、[移行・復旧手順](../../Tools/CueRuntimeMigration/README.md)を参照してください。
