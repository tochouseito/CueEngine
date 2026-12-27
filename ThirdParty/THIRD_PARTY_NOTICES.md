# Third-party notices

## CueEngine MCP・CueEditor MCP（開発ツール専用）

- [Model Context Protocol TypeScript SDK](https://github.com/modelcontextprotocol/typescript-sdk) `@modelcontextprotocol/sdk` 1.32.3、MIT、Copyright (c) 2024 Anthropic, PBC
- [Zod](https://github.com/colinhacks/zod) 4.6.7、MIT、Copyright (c) 2025 Colin McDonnell

[CueEngine MCP](../Tools/CueEngineMCP/package-lock.json) と [CueEditor MCP](../Tools/CueEditorMCP/package-lock.json) の各ロックファイルに取得先と整合性情報を記録する。
開発環境で npm から取得し、Engine SDK・Editor・製品 App には同梱しない。
開発ツールを依存物と一緒に再配布する場合は、依存パッケージごとの著作権表記・許諾文を保持する。
直接依存の原文は各ツールのインストール先の `node_modules/@modelcontextprotocol/sdk/LICENSE` と
`node_modules/zod/LICENSE` にある。

## Game UI・Asset Database・Navigation

| 対象 | 採用版と出自 | 配布条件 |
|---|---|---|
| FreeType | [2.14.3](https://freetype.org/) | [FreeType Project License](Licenses/FreeType-FTL.txt) を選択。This software is based in part on the work of the FreeType Team. |
| HarfBuzz | [14.5.1](https://github.com/harfbuzz/harfbuzz) | [Old MIT](Licenses/HarfBuzz-MIT.txt) の著作権と許諾文を保持する |
| SQLite | [3.53.4](https://sqlite.org/copyright.html) | [Public domain](Licenses/SQLite-PublicDomain.txt)。Cooker 専用 |
| Recast Navigation | [1.6.0](https://github.com/recastnavigation/recastnavigation) | [zlib](Licenses/RecastNavigation-zlib.txt)。Recast、Detour、DetourCrowd、DetourTileCache を含む |

上記は vcpkg の固定レジストリから取得する。FreeType と HarfBuzz は追加機能なしでビルドし、Noto Sans JP とライセンスを製品にも同梱する。
Recast の vcpkg Port で適用される詳細メッシュ境界の修正は Port のパッチに由来する。オリジナルのソース配布時にはライセンスを保持する。
Windows の音響計算は Windows SDK の X3DAudio を使う。OS のシステム DLL はコピーしない。

## DirectXShaderCompiler

- 出自: https://github.com/microsoft/DirectXShaderCompiler/releases/tag/v1.9.2609
- Version: `1.9.2609`（Windows Archive `dxc_2026_09_29.zip`）
- Archive SHA-256: `ad31b1fc8443175d204f77a611fdb3ef2ec42759bdc2f1167368de24a4a7e7f1`
- License: 公式 Archive の MS / LLVM / MIT / HLSL License を保持する。全体を MIT とみなさない
- 原文: `Licenses/DirectXShaderCompiler-MS.txt`、`DirectXShaderCompiler-LLVM.txt`、
  `DirectXShaderCompiler-MIT.txt`、`DirectXShaderCompiler-HLSL.txt`

公式 Archive の対 DLL と対応 Notice を Hash 検証して利用する。Windows SDK の任意の bin を再配布元にしない。
Engine / Editor Package と DXC を含む実行物に、対応する License / Notice を同梱する。
本体・SDK・Debug CRT の配布条件は [Windows 再配布監査](../Docs/Research/Hub-Windows-Redistribution-Audit.md) を参照。

## DirectXTex texconv

- 出自: https://github.com/microsoft/DirectXTex/releases/tag/may2026
- Version: `may2026` の Windows x64 `texconv.exe`
- SHA-256: `dcfdec10244e02cf5037fba089c55fb7e1326b1c8181742d77d15fa5cb5eef06`
- License: [MIT](Licenses/DirectXTex-MIT.txt)

Windows 向け Texture Cook の初回に公式 Binary を取得し、Hash を照合して Intermediate の Tool Cache へ保存する。製品 App へは Cook 済み DDS を収録した Asset Pack を配置する。

## WinPixEventRuntime

- 出自: https://github.com/microsoft/PixEvents
- 公式 Package: https://www.nuget.org/packages/WinPixEventRuntime/1.0.240308001
- Version: `1.0.240308001`
- Archive SHA-256: `726acc93d6968e2146261a1e415521747d50ad69894c2b42b5d0d4c29fd66ec4`
- License: MIT、全文は [Licenses/WinPixEventRuntime-MIT.txt](Licenses/WinPixEventRuntime-MIT.txt)
- 同梱 Notice: [Licenses/WinPixEventRuntime-ThirdPartyNotices.txt](Licenses/WinPixEventRuntime-ThirdPartyNotices.txt)

公式 Archive を CMake で Hash 検証して展開し、Header と x64 DLL／Import Library を変更せず利用する。NuGet restore は実行しない。Debug／Development の FrameGraph Pass の PIX Marker に使用し、Release では Marker を無効にする。Binary 配布時は DLL と上記 License／Notice を同梱する。

## TracyX Client

- 出自: [tochouseito/TracyX](https://github.com/tochouseito/TracyX)、`tracyx-v1.1.0`
- 上流 Tracy: `0.15.0`（`aa5240ca19dd4978784b76f769f067cdda647615`）
- License: [BSD 3-Clause](Licenses/TracyX-BSD-3-Clause.txt)、[libbacktrace Notice](Licenses/TracyX-libbacktrace.txt)

開発者が `CUE_ENABLE_TRACYX=ON` と `CUE_TRACYX_SOURCE_DIR` を明示した Debug／Development に Client と Frame Bridge を静的 Link する。Viewer と Agent は TracyX の独立した配布物を利用する。Client を含む Binary と Source の再配布では、上記の Copyright、許諾条件と免責文を添付する。

## Jolt Physics

- 出自: [jrouwe/JoltPhysics](https://github.com/jrouwe/JoltPhysics/tree/v5.5.0)
- vcpkg Port: `joltphysics` Version `5.5.0`
- License: MIT、全文は [Licenses/Jolt-MIT.txt](Licenses/Jolt-MIT.txt)

物理 Runtime に静的 Link する。再配布する Engine SDK と製品 App に Copyright と許諾文を同梱する。

## Dear ImGui

- 出自: https://github.com/ocornut/imgui
- 上流 Tag: `v1.92.9b-docking`
- vcpkg Port: `imgui` Version `1.92.9`
- Registry baseline: `19780d9cdf84d0944cf9a318666703b89ab6629c`
- Feature: `docking-experimental`、`win32-binding`、`dx12-binding`
- License: MIT、全文は [Licenses/ImGui-MIT.txt](Licenses/ImGui-MIT.txt)
- 対象: Core、Demo、公式 Win32／DirectX 12 Backend、同梱 Font／補助実装

第三者 Source は変更せず、vcpkg の公式 Port を利用する。Dear ImGui を含む Editor Binary または Source を再配布する場合は、上記 License の Copyright と許諾文を同梱する。Source 内の補助実装に付属する Notice も保持する。

### 埋め込み Font と補助実装

`v1.92.9b-docking` の `imgui_draw.cpp` / `docs/FONTS.md` を照合した。Editor は下記の追加 Font を使用するが、既定 Font の除外定義は設定していないため、Binary に含まれる次の Notice も保持する。

| 対象 | License / 帰属 | 保持する File |
| --- | --- | --- |
| ProggyClean | MIT、Copyright (c) 2004, 2005 Tristan Grimmer | [Licenses/ProggyClean-MIT.txt](Licenses/ProggyClean-MIT.txt) |
| ProggyForever | MIT、Copyright (c) 2026 Disco Hello / Copyright (c) 2019,2023 Tristan Grimmer | [Licenses/ProggyForever-MIT.txt](Licenses/ProggyForever-MIT.txt) |
| `imstb_rectpack.h` / `imstb_textedit.h` / `imstb_truetype.h` | MIT または Public Domain から MIT を選択、Copyright (c) 2017 Sean Barrett | [Licenses/ImGui-STB-Licenses.txt](Licenses/ImGui-STB-Licenses.txt) |
| 日本語 Glyph Range の Code Point 集合 | 上流が示す文化庁・法務省由来データ、CC BY 4.0 | [Licenses/ImGui-JapaneseGlyphRanges-Notice.txt](Licenses/ImGui-JapaneseGlyphRanges-Notice.txt) |

Font の帰属表記は固定 ImGui Tag に一致する。MIT 全文は ProggyClean の上流 Commit `139ec08a38096161291792313ef5803fc4f0e37b` の `LICENSE`、ProggyForever の上流 Commit `f8868ba43bb42c4d88454d03ad81cbd139789f72` の `LICENSE.txt` から保持した。stb は固定 ImGui Tag に含まれる 3 Header の共通 License Block を保持した。

`misc/fonts/` の追加 Font や第三者の ImGui 拡張を将来配布する場合は、上表の範囲に含めず個別に License を確認する。

### ImGuizmo

- 出自: [CedricGuillemet/ImGuizmo](https://github.com/CedricGuillemet/ImGuizmo/tree/1.10)
- vcpkg Port: `imguizmo` Version `1.10`、同じ Registry baseline を使用
- 上流 Commit: `b796ac3b861afc6e91ca74e4611effd9c9527367`
- License: MIT、全文は [Licenses/ImGuizmo-MIT.txt](Licenses/ImGuizmo-MIT.txt)

Editor の Scene View に静的 Link する。配布用 Editor と SDK に Copyright と許諾文を同梱する。

### Editor の追加 Font

旧 CueEngine の未改変 TTF を `Fonts/` に保持する。取得元 Commit、Font Version と SHA-256 は
[Fonts/README.md](Fonts/README.md) に記録する。File 内の Copyright / License Metadata は保持する。

| Font | 出自 | License / 同梱文書 |
| --- | --- | --- |
| Inter | https://github.com/rsms/inter | [Inter-OFL.txt](Licenses/Inter-OFL.txt)、SIL OFL 1.1 |
| Noto Sans JP | https://github.com/notofonts/noto-cjk | [NotoSansJP-OFL.txt](Licenses/NotoSansJP-OFL.txt)、SIL OFL 1.1 |
| JetBrains Mono | https://github.com/JetBrains/JetBrainsMono | [JetBrainsMono-OFL.txt](Licenses/JetBrainsMono-OFL.txt)、SIL OFL 1.1 |
| Material Symbols Outlined | https://github.com/google/material-design-icons | [MaterialSymbols-Apache-2.0.txt](Licenses/MaterialSymbols-Apache-2.0.txt)、[MaterialSymbols-Notice.txt](Licenses/MaterialSymbols-Notice.txt) |

OFL Font は元の License と Copyright を添付し、Font 単体で販売しない。改変する場合は Reserved Font Name の条件も確認する。
Material Symbols は Apache-2.0 の全文と上記帰属表示を含める。TTF を変換・改変する場合はその旨を明記する。
Editor の Binary 配置と Source-backed SDK の両方に Font / License を同梱する。

## Assimp

- 出自: https://github.com/assimp/assimp/releases/tag/v6.0.4
- Version: `6.0.4`。vcpkg Overlay Port が公式 Source Archive の SHA-512 を検証する
- License: [BSD 3-Clause](Licenses/Assimp-BSD-3-Clause.txt)
- 同梱ライブラリ: [Assimp bundled library notices](Licenses/Assimp-ThirdParty-Notices.txt)

Wavefront OBJ と glTF Importer を有効にし、Editor の OBJ／GLB 取り込みに静的リンクする。配布する Editor は上記 License と Notice を同梱する。製品 App は Cook 済みモデルを読み込む。

## ozz-animation

- 出自: [guillaumeblanc/ozz-animation 0.16.0](https://github.com/guillaumeblanc/ozz-animation/releases/tag/0.16.0)
- Archive SHA-256: `a7a34322344e9d839eaf637bbc463404c6aed3f52583dea95c856fea580c2693`
- License: MIT、全文は [Licenses/OzzAnimation-MIT.txt](Licenses/OzzAnimation-MIT.txt)

公式 Source を確認して、Clip の圧縮と骨格の姿勢計算に使う Library を静的 Link する。配布する Engine SDK、Editor、製品 App には上記の Copyright と許諾文を添付する。

## Xiph.Org Ogg / Vorbis

- [libogg](https://github.com/xiph/ogg) と [libvorbis](https://github.com/xiph/vorbis) は vcpkg の Manifest で取得する。
- Editor Play と Windows 製品 App の Ogg Vorbis 再生に使い、DLL と [libogg](Licenses/LibOgg-BSD-3-Clause.txt)・[libvorbis](Licenses/LibVorbis-BSD-3-Clause.txt) の BSD 3-Clause ライセンスを同梱する。

## meshoptimizer

- [meshoptimizer 1.0.1](https://github.com/zeux/meshoptimizer/releases/tag/v1.0.1) を SHA-512 で固定した vcpkg Overlay Port で取得する。
- Material 区画を維持した頂点キャッシュ最適化と、同じ頂点を使う LOD の生成に使用する。
- Editor・製品 App に静的リンクし、[MIT ライセンス](Licenses/Meshoptimizer-MIT.txt) を同梱する。

## vcpkg

- 出自: https://github.com/microsoft/vcpkg
- 取得に利用した Tool: `2026-07-27-98d7cb0cf1f4686a3e43aa5672b6230c1d56bce8`（Visual Studio 同梱）
- Registry の Build 補助 Port: `vcpkg-cmake`（`2025-08-07`）、`vcpkg-cmake-config`（`2026-07-21`）。Manifest baseline で固定
- License: MIT、全文は [Licenses/vcpkg-MIT.txt](Licenses/vcpkg-MIT.txt)

`vcpkg-cmake-config` に付属する Notice は [Licenses/VcpkgCMakeConfig-MIT.txt](Licenses/VcpkgCMakeConfig-MIT.txt) に保持する。

vcpkg Tool と Build 補助 Port は開発時に利用し、Editor Binary には含めない。これらの Source／Script を再配布する場合は Copyright と許諾文を保持する。

## First-party 移植 Source

`Cue.ECS` は同じ所有者の旧 `CueEngineLegacy` の自作実装であり、第三者 ECS Library ではない。出典 Commit は `8476b656c24e4ef6262761fefed9b37566932306`、元の MIT License は [../Engine/Source/ECS/LICENSE.txt](../Engine/Source/ECS/LICENSE.txt) に保持する。詳細は [ECS 移植記録](../Docs/Research/M11-Legacy-ECS-Migration.md) を参照する。

元の Root と ECS の License は Copyright が `[year] [fullname]` だったが、2026-11-04 のユーザー明示指定により `Copyright (c) 2026 tochouseito` へ更新した。MIT の許諾本文は変更していない。第三者の Copyright は本表記で置き換えない。

## FreeType

- [FreeType 2.14.3](https://freetype.org/) をゲーム UI のグリフ生成に使用します。配布には [FreeType Project License](Licenses/FreeType-FTL.txt) を選択します。
- Portions of this software are copyright © 2026 The FreeType Project (www.freetype.org). All rights reserved.

## HarfBuzz

- [HarfBuzz 14.5.1](https://github.com/harfbuzz/harfbuzz) を文字の配置に使用します。[著作権表示と許諾条件](Licenses/HarfBuzz-MIT.txt) を同梱します。

## SQLite

- [SQLite 3.53.4](https://sqlite.org/) は制作時の依存関係と差分 Cook の管理に使用します。[Public Domain](Licenses/SQLite-PublicDomain.txt) です。

## Recast Navigation

- [Recast Navigation 1.6.0](https://github.com/recastnavigation/recastnavigation) の Recast、Detour、DetourCrowd、DetourTileCache を経路探索と群衆移動に使用します。[zlib License](Licenses/RecastNavigation-zlib.txt) を同梱します。

## X3DAudio

- Windows SDK の X3DAudio API を使用します。Windows のシステム DLL は同梱しません。
