# Multiplay — 2人用オンライン Co-op Mod

2台のPCでそれぞれ起動したゲーム同士を、IPアドレス指定で直接つなぐ2人用オンライン協力プレイ Mod です。
ホスト／クライアント方式で、お互いのプレイヤーキャラクターと乗っている車両を同期して一緒にフリーロームできます。

ベースは [Friendzone](https://github.com/Galacticlink/Friendzone)（MIT License）で、本体は通常の `larp` ＋ `ViceHook.dll` ＋ `Multiplay.asi` だけで動作します（分割画面用のパッチ済み実行ファイルは不要です）。

## できること

- IP直結（LAN / Tailscale 等の仮想LAN）での2人プレイ
- プレイヤーキャラクターの位置・向き・歩行／走行・武器の同期
- 乗っている車両の生成と姿勢の同期
- 相手の頭上への名前表示と、マップ上の Blip 表示
- ゲーム内時刻の同期（ホスト基準）
- 天候の同期（ホスト基準）
- PvP（殴り合い・射撃のモーション再現とダメージ同期）
- 接続が切れた相手キャラクターの自動再生成、範囲外での安全な待機と復帰

同期しないもの（対象外）: 街中のNPC・一般車両、ミッション進行、物理衝突の厳密な一致。

## 動作環境

- `larp` が動作する Windows PC × 2台
- `ViceHook.dll` とローダー（`bin\xinput1_4.dll`）: 本家 [Kerosene](https://github.com/ACDevkit/Kerosene) の公式リリース v0.10.0-alpha に同梱のものを使用します（下記「ビルド」参照。リポジトリには含めていません）

## 導入（リリース物を使う場合）

GitHub Actions の Artifact `multiplaymod-mvp` を展開すると、そのまま配置できる構成になっています。

```
bin\xinput1_4.dll
mods\ViceHook.dll
mods\Multiplay.asi
mods\Multiplay\        （データファイル一式と online.ini）
```

`bin` と `mods` を自分の `larp` フォルダへそのままコピーしてください。リネームは不要です。
なお、初期の試作版でデータが `mods\Kerosene\` に作られている場合は、初回起動時に `mods\Multiplay\` へ自動で引き継がれます。

ゲームを通常どおり起動し、**F5** でメニューを開きます。

## 遊び方

1. 両方のPCに導入し、ゲームを起動します。
2. ホスト側: **F5 → Online Co-op → Host (Port)**（既定の UDP ポートは **27450**）。Windows ファイアウォールで受信を許可してください。
3. クライアント側: **F5 → Online Co-op → Join IP** で `ホストのIP:27450` を入力します（初期値は `10.12.24.233:27450`）。
4. `Status` に接続状態・相手の名前・距離・Ping が表示されます。
5. **Disconnect** で切断すると、相手のキャラクターと車両は自分のゲームから消えます。10秒間パケットが届かない場合も自動で切断します。

## メニュー（Online Co-op）

| 項目 | 内容 |
|---|---|
| Host (Port) | 指定ポートで待ち受け開始 |
| Join IP | 接続先 `IP:Port` を入力して接続 |
| Disconnect | 切断 |
| Status | 状態・相手名・距離・Ping・同期誤差などの表示 |
| RemotePed | 相手キャラクターの存在・モデル・距離などのデバッグ表示 |
| Player Name | 相手の画面で自分の頭上に表示される名前 |
| Host Port | 待ち受け UDP ポート（既定 27450） |
| Movement Mode | `Animated (Task)`（既定、歩行タスクでアニメーション付き）／ `Direct Lerp`（毎フレーム直接補間） |
| Sync Time | ゲーム内時刻の同期（既定 ON） |
| Sync Weather | 天候の同期（既定 ON） |
| PvP Mode | 殴り合い・ダメージ同期の有効化（既定 ON） |
| Remote Player Invincible | 相手キャラクターを無敵にする（既定 OFF。PvP OFF の間も無敵になります） |
| Force Generic Ped Model | 相手を一般市民モデルで強制生成する、切り分け用テスト機能（既定 OFF） |

## 設定ファイル（online.ini）

実ファイルは `mods\Multiplay\online.ini` です（メニューから変更すると自動で保存されます）。

| キー | 内容 | 既定値 |
|---|---|---|
| `name` | 相手の画面で頭上に表示される自分の名前 | `Player` |
| `host_port` | Host の待ち受け UDP ポート | `27450` |
| `join_ip` / `join_port` | Join ダイアログの初期値 | `10.12.24.233` / `27450` |
| `remote_invincible` | 相手キャラクターの無敵 | `0` |
| `interp_delay_ms` | 補間バッファ（ミリ秒） | `100` |
| `move_mode` | `0` = Animated (Task) / `1` = Direct Lerp | `0` |
| `sync_time` | 時刻同期 | `1` |
| `sync_weather` | 天候同期 | `1` |
| `pvp_mode` | PvP | `1` |
| `force_generic_model` | 一般市民モデルで強制生成 | `0` |

## 同期の仕組み（概要）

- 通信は Winsock2 の UDP 自前実装、スナップショット 20Hz。重要なイベント（ダメージ等）だけ ACK＋再送付きで送ります。
- 時刻はホストが基準です。クライアントは接続直後に即座に合わせ、その後は1分以上ズレたときだけ再同期します（毎フレーム上書きはしません）。
- 天候もホスト基準で、接続時と変化したときだけ適用します。
- 相手キャラクターは約180m以内でのみ生成され、200m以上離れると消えて Blip だけが残ります。モデルが読み込めない場合は自分のプレイヤーモデルで代替生成し、失敗したモデルキーを `ViceHook.log` に記録します。
- 両方のPCで同じバージョンを使ってください（プロトコルに互換性がない版同士は接続できません）。

## ビルド

### ローカル（Windows）

Visual Studio 2022 以降（「C++ によるデスクトップ開発」）で:

```
build.bat
```

`build\Multiplay.asi` が生成されます。

### CI（GitHub Actions）

push すると Windows ランナーで自動ビルドされ、配置構成そのままの Artifact `multiplaymod-mvp` が生成されます。
`ViceHook.dll` と `bin\xinput1_4.dll` はリポジトリに含めず、CI が Kerosene 公式リリース v0.10.0-alpha の zip を取得し、SHA-256 を照合してから同梱します（不一致の場合はジョブが失敗します）。

### ネットワーク層のテスト（1台で可能）

```
tests\netloop\build_net_test.bat
```

同一プロセス内の2ソケットで接続ハンドシェイク、スナップショットの往復、イベントの ACK などを検証します。CI でも毎回実行されます。
ゲーム内での2人プレイの確認にはPCが2台必要です（1台でゲームを2窓開く使い方は保証対象外です）。

## クレジット

- Multiplay は [Friendzone](https://github.com/Galacticlink/Friendzone)（MIT License）をベースにした派生物です。
- Friendzone は [Kerosene](https://github.com/ACDevkit/Kerosene) と ViceHook SDK の上に構築されています。
- ライセンス全文とサードパーティ表記は `LICENSE` と `release/THIRD-PARTY.txt` を参照してください。
