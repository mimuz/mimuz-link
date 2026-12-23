# Linux での使い方

USB の Wi-Fi アダプターをつないだ Linux のコンピューター（Raspberry Pi など）に mimuz-link を入れ、サービスとして動かし、デバイスとペアリングし、MIDI のプログラムやウェブのページから使うまでの手順です。英語版：[mimuz-link on Linux](../linux.md)。

Linux の mimuz-link は、[ta-link](https://github.com/tadfmac/ta-link) だけで動きます。相手の ESP32 のデバイスには、ta-link でビルドしたファームウエア（ファームウエアのページの **ta-link** の欄。[Radios](../../README.md#radios-esp-now-and-ta-link) を参照）を書いておく必要があります。ESP-NOW のファームウエアとはつながりません。まだ実験的な実装です。

| プログラム | 役割 | MIDI のプログラムからの見え方 |
|---|---|---|
| `mlink-bridge` | ブリッジ。ESP32-S3 のブリッジと同じく、最大 8 台のクライアント（ta-link 版の ESP32-C6、または別のコンピューターの `mlink-port`）をつなぐ | ALSA のクライアント `mi:muz:bridgeLinux-<固有 ID>` と、その 8 つのポート `mi:muz:bridgeLinux-<固有 ID> 1`〜`8`（つながっているクライアントのラベルがポートの名前に付く） |
| `mlink-port` | クライアント。ESP32-C6 のクライアントと同じく、ブリッジ（ta-link 版の ESP32-S3 のブリッジ、または `mlink-bridge`）につながる | ALSA のポート `mimuz-link` が 1 つ |

## 目次

- [用意するもの](#用意するもの)
- [インストール](#インストール)
- [アダプターを NetworkManager から外しておく](#アダプターを-networkmanager-から外しておく)
- [ブリッジ：mlink-bridge](#ブリッジmlink-bridge)
- [クライアント：mlink-port](#クライアントmlink-port)
- [MIDI のプログラムやウェブのページから使う](#midi-のプログラムやウェブのページから使う)
- [コンピューターからの命令](#コンピューターからの命令)
- [アンインストール](#アンインストール)
- [うまくいかないとき](#うまくいかないとき)

## 用意するもの

- ALSA のシーケンサー（`/dev/snd/seq`）のある Linux。確認した環境：Raspberry Pi 4、Raspberry Pi OS（Debian 13、Linux 6.12）。
- ta-link が対応している USB の Wi-Fi アダプター。ta-link の [port/linux/README.md](https://github.com/tadfmac/ta-link/blob/main/port/linux/README.md) の表を見てください。確認したもの：MT7612U。
  アダプターはモニターモードにして mimuz-link 専用に使います。コンピューター自身のネットワークには、別の口（有線 LAN や内蔵の Wi-Fi）が要ります。
- C コンパイラー、`make`、`git`（`sudo apt install build-essential git`）。ほかの開発用のパッケージは要りません。
- ポートを確かめたりつないだりするための `aconnect`（`sudo apt install alsa-utils`）。

以下の例では、アダプターを `wlan1` としています。アダプターをつないだときに増えるものを、`ip link`（または `iw dev`）で確かめてください。

## インストール

```sh
git clone --recursive https://github.com/mimuz/mimuz-link.git
cd mimuz-link/linux
make                  # build/mlink-bridge と build/mlink-port
make test             # 任意：ALSA のシーケンサーの往復の試験（無線は使わない）
sudo make install     # /usr/local/bin と、systemd のユニット mlink-bridge@.service、mlink-port@.service
```

`--recursive` を付けずに clone した場合は、先に `git submodule update --init` を実行してください（ta-link は `third_party/ta-link` のサブモジュールです）。`make install` は、ライセンスも `/usr/local/share/doc/mimuz-link` に入れます（mimuz-link は MIT、ta-link は Apache License 2.0 と NOTICE）。`PREFIX=` で `/usr/local` を変えられます。

## アダプターを NetworkManager から外しておく

どちらのプログラムも、起動時にアダプターを NetworkManager から外します（サービスが使う `--setup`）。NetworkManager やコンピューターを再起動したときに取り戻されないよう、このアダプターを管理しない設定を入れておきます。起動のたびに `wlan0` と `wlan1` が入れ替わることがあるので、MAC アドレスで指定するのが確実です。

```sh
cat /sys/class/net/wlan1/address          # 例：40:a5:ef:5f:68:aa
sudo tee /etc/NetworkManager/conf.d/mimuz-link.conf <<'EOF'
[keyfile]
unmanaged-devices=mac:40:a5:ef:5f:68:aa
EOF
sudo systemctl reload NetworkManager
```

NetworkManager を使っていないシステムでは、何もしなくてかまいません。アダプターに `wpa_supplicant` などの Wi-Fi の管理のプログラムを動かさないでください。

## ブリッジ：mlink-bridge

**1. サービスとして起動します。** インスタンスの名前はアダプターの名前です。オプションは `/etc/mimuz-link/bridge-<アダプター>.env` に書きます。

```sh
sudo mkdir -p /etc/mimuz-link
echo 'MLINK_BRIDGE_OPTS="--ch 13"' | sudo tee /etc/mimuz-link/bridge-wlan1.env    # 無線のチャンネル 1〜13
sudo systemctl enable --now mlink-bridge@wlan1
systemctl status mlink-bridge@wlan1
aconnect -l               # クライアント "mi:muz:bridgeLinux-<固有 ID>" とポート 1〜8
```

- Linux のブリッジは、起動時に無線のチャンネルを調べて選びません（ESP32 のブリッジは調べます）。`--ch` があればそれを、なければ保存したチャンネルを、それもなければ 13 を使います。周りの Wi-Fi があまり使っていないチャンネルを選んでください。あとから `switch_channel` で、クライアントごと移せます。
- ほかのオプション（`mlink-bridge` を引数なしで実行すると一覧が出ます）：`--no-pair`（新しいペアリングを受けない）、`--rate N`（無線の速度）、`-v`（接続と、10 秒ごとの統計を記録する）。
- 記録：`journalctl -u mlink-bridge@wlan1 -f`。
- 状態（チャンネル、登録したクライアント）：`/var/lib/mimuz-link/bridge-wlan1.conf`。

**2. クライアントをペアリングします。** ESP32 のブリッジと同じく、クライアントはブリッジのすぐそばでしかペアリングできません。USB の Wi-Fi アダプターから数 cm 以内に近づけてください（ブリッジは、電波の強さが -55 dBm 以上のペアリングの要求しか受けません）。

- ta-link 版の ESP32-C6 のクライアントは、ブリッジが決まっていないとき（新しいクライアントや、`unpair` の後）、自分でペアリングします。
- 以前に ESP-NOW のブリッジとペアリングしたクライアントは、このブリッジに「登録されていない」と断られます。ペアリングを消して（`unpair`）、ここでペアリングし直してください。
- 一度ペアリングすれば、クライアントは無線の届く範囲のどこからでもつながります。ブリッジやコンピューターを再起動しても同じです。

**3. 確かめます。** `aconnect -l` では、つながっているクライアントのラベルがポートの名前に出ます（例：`mi:muz:bridgeLinux-GANlNsYg000 1 N1`）。[コンピューターからの命令](#コンピューターからの命令)も使えます。

## クライアント：mlink-port

**1. 最初に一度だけペアリングします。** アダプターをブリッジ（ta-link 版の ESP32-S3 のブリッジ、または別のコンピューターの `mlink-bridge`）に近づけ、ラベルを付けます。

```sh
sudo mlink-port wlan1 --setup --pair --label linux1
```

チャンネル 1〜13 でブリッジを探し、登録して、ブリッジを保存し、つながります。Ctrl-C で止めます。

**2. サービスとして起動します。**

```sh
echo 'MLINK_PORT_OPTS="--listen 0000"' | sudo tee /etc/mimuz-link/port-wlan1.env   # 任意
sudo systemctl enable --now mlink-port@wlan1
aconnect -l               # クライアント "mimuz-link"、ポート "mimuz-link port"
```

- 保存したブリッジに、無線の届く範囲のどこからでもつながります。ブリッジがチャンネルを移ったときも付いていきます。
- ブリッジ（と、ブリッジを通したウェブのページ）から、ESP32-C6 のクライアントと同じく、設定のコマンドでラベル、受けるチャンネル、Note On を捨てるまでの時間を変えたり、アプリの領域を使ったりできます。眠ることはありません（`awake_max_ms=0`）。
- ブリッジがこのクライアントを覚えていないときや、`unpair` を受けたときは、止まります。サービスも起動し直しません。手順 1 でペアリングし直してから、`sudo systemctl restart mlink-port@wlan1` を実行してください。
- 状態（ブリッジ、チャンネル、ラベル、受けるチャンネル）：`/var/lib/mimuz-link/port-wlan1.conf`。アプリの領域：`port-wlan1.conf.app`。

## MIDI のプログラムやウェブのページから使う

- **MIDI のプログラム（DAW、シンセサイザー、`aconnect`）：** どのポートも、普通の ALSA のシーケンサーのポートです。ブリッジでは、ESP32 のブリッジと同じく、クライアントはつながったときに空いている最も小さいポートに入ります。ポートの名前にはラベルが出ます。PipeWire や JACK からは、それぞれの ALSA の MIDI のつなぎを通して見えます。
- **ウェブのページと Node.js（mimuz-link のウェブのドライバー、コンソール）：** ドライバーは、Linux のブリッジを `mi:muz:bridgeLinux-<固有 ID>` という名前で見つけ、ESP32 のブリッジと同じ SysEx で話します。どのポートにどのクライアントがいるか、接続と切断の知らせ、ブリッジへの設定のコマンド、クライアントへ中継する設定のコマンド、のすべてです。同じコンピューターの Chromium か Chrome を使い、MIDI（SysEx を含む）の使用を求められたら許可してください。クライアントは、ポートではなく、名前・ラベル・モデルで選びます。
- 1 つのポートを、複数のプログラムが同時に使えます。ブリッジの SysEx の返事は、そのポートにつないだすべてのプログラムに届きます。ブリッジに SysEx を送らない MIDI のプログラムには、SysEx は届きません。

## コンピューターからの命令

サービスでもウェブのページからでも、ブリッジの[設定のコマンド](../config-commands.md)を使えます。コンピューターの上では、ブリッジの命令用の FIFO に 1 行書きます。返事は記録に出ます。

```sh
echo ports | sudo tee /var/lib/mimuz-link/bridge-wlan1.ctl
journalctl -u mlink-bridge@wlan1 -n 5 -o cat
```

| 命令 | すること |
|---|---|
| `info` | 名前、版、チャンネル、使っているポートの数、登録の数、無線（`platform=linux`） |
| `ports` | つながっているクライアント（ポート、MAC、ラベル、モデル、電波の強さなど） |
| `registry` | 登録したクライアント |
| `unregister <MAC\|all>` | 登録を消す |
| `port <n> <命令>` | ポート n のクライアントで設定のコマンドを実行する。例：`port 1 set label N1` |
| `switch_channel <1-13>` | ブリッジとクライアントを別のチャンネルに移す（保存する） |
| `label_request [<port>\|all]` | クライアントにラベルを知らせ直してもらう |
| `get`、`set noteon_max_age_ms <0-2000>` | クライアントへの MIDI で、Note On を捨てるまでの時間（保存する） |
| `stats` | 数え上げた値（Linux だけ） |

`survey` と `resurvey` は、Linux では使えません。シリアルと同じく、行の先頭に `@<id>` を付けてもかまいません。

## アンインストール

```sh
sudo systemctl disable --now mlink-bridge@wlan1 mlink-port@wlan1
cd mimuz-link/linux && sudo make uninstall
sudo rm -f /etc/NetworkManager/conf.d/mimuz-link.conf
sudo rm -rf /etc/mimuz-link /var/lib/mimuz-link        # 設定と登録も要らなければ
```

アダプターを NetworkManager に戻すには、アダプターを抜いて差し直すか、コンピューターを再起動してください（NetworkManager の設定を読み直すだけでは、アダプターを見つけ直しません）。

## うまくいかないとき

| 症状 | 確かめること |
|---|---|
| サービスがすぐ止まる | `journalctl -u mlink-bridge@wlan1` で、アダプターの名前、対応しているアダプターか、root で動いているか。 |
| クライアントがペアリングできない | アダプターにもっと近づける。`-v` を付けると、ブリッジが「pairing request ignored (RSSI …)」と記録する。 |
| クライアントが断られる（not registered） | 別のブリッジか ESP-NOW でペアリングしたもの。`unpair` して、ペアリングし直す。ESP32 のクライアントには ta-link 版が要る。 |
| ウェブのコンソールがブリッジを見つけない | 同じコンピューターの Chromium で、SysEx を含む MIDI を許可したか。`aconnect -l` に `mi:muz:bridgeLinux-…` が出ているか。 |
| MIDI が遅れる、抜ける | 別のチャンネルにする（`switch_channel`）。アダプターを USB 3 の口やコンピューター自身の Wi-Fi から離す。 |

プログラムの詳しいこと（すべてのオプション、測った結果）：[linux/README.md](../../linux/README.md)。
