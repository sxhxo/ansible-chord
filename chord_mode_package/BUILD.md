# Ansible "Chord" モード — Codespacesビルド手順

新しいクロマチックキーボードモード(`mGridChord`)を組み込んだAnsibleファームウェアを、
GitHub Codespaces上でビルドするための手順です。

## 0. このフォルダの内容

```
chord_mode_package/
├── setup_chord_mode.sh        ← リポジトリのクローン＋パッチ適用を自動化
├── ansible_chord_main.patch   ← メインリポジトリ側の変更(diff)
├── libavr32_changes.patch     ← libavr32サブモジュール側の変更(diff)
├── ansible_chord.c            ← 新規モード本体(パッチ失敗時の手動コピー用)
├── ansible_chord.h            ← 新規モードヘッダ(同上)
└── BUILD.md                   ← このファイル
```

## 1. Codespaceを開く

GitHubで適当なリポジトリ（自分の空リポジトリでもOK）を作り、Codespaceを起動します。
あるいは `github.dev` ではなく **Codespaces (フルVM)** を使ってください — AVR32ツールチェインを
インストールするのでブラウザ内エディタだけの`github.dev`では動きません。

このフォルダ(`chord_mode_package/`)をCodespaceにアップロードするか、`git clone`先に配置してください。

## 2. AVR32クロスコンパイラをインストール

Ansible公式の`.travis.yml`に準拠した、動作確認済みの手順です。

```bash
cd ~
git clone https://github.com/samdoshi/avr32-toolchain-linux.git deps/avr32-toolchain-linux
cd deps/avr32-toolchain-linux
tar xvfz avr32-gnu-toolchain-3.4.3.820-linux.any.x86_64.tar.gz
mv avr32-gnu-toolchain-linux_x86_64 $HOME/avr32-tools
unzip avr32-headers-6.2.0.742.zip -d $HOME/avr32-tools/avr32/include

export PATH="$HOME/avr32-tools/bin:$PATH"
# 確認:
avr32-gcc --version
```

`avr32-gcc --version`でバージョン文字列が出れば成功です。

> **もしこのリポジトリのtar.gzが取得できない場合**（リンク切れ等）:
> `scanner-darkly/avr32-toolchain` をソースからビルドする方法もありますが、
> ビルドに数時間かかります。
> ```bash
> sudo apt update && sudo apt install -y curl flex bison libgmp3-dev libmpfr-dev \
>   autoconf build-essential libncurses5-dev libmpc-dev texinfo gperf unzip
> cd ~
> git clone https://github.com/scanner-darkly/avr32-toolchain
> cd avr32-toolchain
> PREFIX=$HOME/avr32-tools make install-cross
> export PATH="$HOME/avr32-tools/bin:$PATH"
> ```

## 3. リポジトリをクローン＆パッチ適用

```bash
cd ~
bash /path/to/chord_mode_package/setup_chord_mode.sh
```

これで `~/ansible/` にパッチ適用済みのソースツリーができます。
スクリプトの内容:
1. `monome/ansible` を `git clone`
2. `git submodule update --init --recursive` で `libavr32` 等を取得
3. `ansible_chord_main.patch` をメインリポジトリに適用
4. `libavr32_changes.patch` を `libavr32/` サブモジュールに適用

## 4. ビルド

```bash
export PATH="$HOME/avr32-tools/bin:$PATH"
cd ~/ansible/src
make
```

成功すると `src/ansible.hex` ができます。これが新しい`chord`モード入りのファームウェアです。

## 5. 動作確認（任意・実機なしでもできる範囲）

```bash
ls -la ansible.hex
avr32-size -A ansible.elf   # メモリ使用量の確認
```

`avr32-size`で `.data` + `.bss` がチップのSRAM容量(32KB or 64KB、モデルによる)を
超えていないか確認してください。

## 6. 実機への書き込み

これは手元のMacで行います（Codespaces上ではUSB DFUデバイスにアクセスできません）。
`ansible.hex`をダウンロードし、これまで使っていた`update-firmware.command`と同じ要領で
書き込んでください（dfu-programmer等を使う場合は、Ansible公式READMEのアップロード手順を参照）。

## トラブルシューティング

- **`git apply`が失敗する**: upstreamのansibleリポジトリがこのパッチ作成時点から更新されている
  可能性があります。`git apply --3way`でも失敗する場合は、`ansible_chord.c`/`.h`を直接
  `src/`にコピーし、`ansible_chord_main.patch`の内容を見ながら他のファイルの変更箇所を手動で当ててください。
- **`make`が`fatal error: ftdi.h`等で失敗する**: サブモジュールの初期化(`git submodule update --init --recursive`)
  を忘れている可能性があります。
- **ビルドは通るがサイズオーバーになる**: `ansible_chord.c`内の`held_stack[16]`等の配列サイズを
  小さくするか、不要な機能を削って調整してください。
