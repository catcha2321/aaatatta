# Multiplay

2台のPC同士をIPアドレス指定で直接つなぎ、それぞれの画面に相手のキャラクターと車両を表示して一緒に動けるようにする小さなツールです。

## 配置

配布物を展開して出てくる `bin` と `mods` を、実行環境のフォルダへそのままコピーしてください（リネーム不要）。

```
bin\
mods\
  Multiplay.asi
  Multiplay\
```

起動後、**F5** でメニューが開きます。

## 使い方

1. 片方がメニューの `Online Co-op` → `Host (Port)` で待ち受けます（既定ポート 27450）。
2. もう片方が `Join IP` で相手の `IP:27450` を入力します（初期値 `10.12.24.233:27450`）。
3. 切断は `Disconnect`。10秒間通信が無い場合も自動で切断します。

ファイアウォールで UDP 27450 の受信許可が必要です。両方とも同じバージョンを使ってください。

## 設定

実ファイルは `mods\Multiplay\online.ini` です。メニューで変更すると自動保存されます。

| キー | 内容 | 既定値 |
|---|---|---|
| `name` | 相手の画面で頭上に表示される名前 | `Player` |
| `host_port` | 待ち受けポート | `27450` |
| `join_ip` / `join_port` | 接続ダイアログの初期値 | `10.12.24.233` / `27450` |
| `remote_invincible` | 相手キャラクターの無敵 | `0` |
| `interp_delay_ms` | 補間バッファ（ミリ秒） | `100` |
| `move_mode` | 移動の再現方式 | `0` |
| `sync_time` | 時刻の同期 | `1` |
| `sync_weather` | 天候の同期 | `1` |
| `pvp_mode` | ダメージ同期など | `1` |
| `force_generic_model` | テスト用に相手を汎用モデルで生成 | `0` |

## ビルド

Windows で Visual Studio 2022 以降を使い `build.bat` を実行すると `build\Multiplay.asi` ができます。
push すると自動ビルドが走り、配置構成そのままの配布物が生成されます。

ネットワーク部分だけの動作確認は `tests\netloop\build_net_test.bat` でできます（1台で可能）。
実際の接続確認にはPCが2台必要です。

## ライセンス

同梱の `LICENSE` と `release\THIRD-PARTY.txt` を参照してください。
