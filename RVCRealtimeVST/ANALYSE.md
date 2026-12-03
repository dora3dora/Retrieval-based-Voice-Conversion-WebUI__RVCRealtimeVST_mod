# RVC Realtime VST — コード解析レポート

対象: `RVCRealtimeVST/`（iPlug2 + C++17 + 外部 Python worker による RVC リアルタイム変換 VST2/VST3）

報告済みの症状:

1. DAW で本プラグインを挿したトラックだけ **1〜2 秒遅れて再生**される（DAW のレイテンシー補正＝PDC は有効）
2. オフラインレンダリング（書き出し / フリーズ）で **変換が適用されず無音**になる

---

## 0. 結論（要約）

| # | 根本原因 | 影響 |
|---|---|---|
| 1 | **ワーカーのスループットがリアルタイム制約 `inferMs < blockMs` を超えると、入力リングにバックログが積み上がり遅延が無限大に成長する**。リング容量が 2^20（約 22 秒分）なので、破棄が出る前に数秒単位のズレが発生する | 症状 1 の主因（1〜2 秒） |
| 2 | **DAW 報告レイテンシ `2 × Block` に、Python 側の算法遅延 `Crossfade + SOLA search`（既定 90 ms／最大 110 ms）が含まれていない** | 症状 1 の副因（常に +90 ms） |
| 3 | ドライ遅延ライン（`mTargetDelayFrames = 2B`）とウェット系の実際の遅延（`2B + CF + S`）が不一致 | Mix < 100 % で二重音／位相ずれ |
| 4 | **オフライン時は `process()` が wall-clock より速く呼ばれる**ため出力リングが枯れ、`wetRead = 0` → ゼロ埋め → Mix 100 % なので無音。同時に入力リングが溢れて入力も破棄される | 症状 2 の直接原因 |
| 5 | `GetRenderingOffline()` をプラグイン側で一度も参照しておらず、オフライン専用の同期駆動パスが存在しない | 症状 2 の設計上の欠陥 |
| 6 | `SetTailSize()` を呼んでいない（tail = 0）ため、レンダリング末尾でパイプライン内に残った `L` サンプル分が切り捨てられる | 症状 2 の補助原因 |
| 7 | Python 側の解析ウィンドウが `extra + crossfade + sola_search + block` で、`return_length` が実際に使う範囲より `crossfade − sola_buffer` 分だけ長い | 無駄な再解析（=`T` 増）と余剰遅延 |

VST2/VST3 の API 適用作業（`getLatencySamples`, `initialDelay`, `audioMasterIOChanged`, `SetRenderingOffline`）は iPlug2 側で正しく実装されている。
**問題はすべて本プロジェクト側の DSP／スレッド設計にある**と判断する。

---

## 1. アーキテクチャ概要

```
DAW audio thread              WorkerClient thread                Python process
────────────────              ───────────────────                ──────────────
ProcessBlock()                threadMain()                       rvc_worker.py
  pushInput ─────────────►  inputRing_ (SPSC, 2^20 f)
                             │ readable() >= blockFrames ?
                             │ processOneBlock()
                             ├─ memcpy → shared mem (4KB header + in/out)
                             ├─ SetEvent(request) ─────────►  wait(request) → engine.process()
                             ├─ WaitForSingleObject(response) ◄─ response_event.set()
                             └─ memcpy ◄── shared mem
                             outputRing_.push ────────►  popOutput() ─► mix / dry delay ─► DAW
```

### 主要ファイルと責任

| ファイル | 責任 |
|---|---|
| `src/RVCRealtime.cpp` | パラメータ、UI、状態シリアライズ、`ProcessBlock()`（dry delay + wet mix）、`OnReset()` で `SetLatency()` |
| `src/WorkerClient.{hpp,cpp}` | Python プロセス起動/監視、共有メモリ + Event IPC、`inputRing_`/`outputRing_`、`processOneBlock()` |
| `src/SpscRing.hpp` | ロックフリー SPSC フロートリング（容量は 2 のべき乗に切り上げ） |
| `worker/rvc_worker.py` | RVC 実時間チェーン（`infer/rtrvc.py` の `RVC.infer()` + SOLA crossfade） |
| `config.h` | `PLUG_LATENCY 12480`, `PLUG_CHANNEL_IO "1-1 1-2 2-2"`, サンプル型（既定 double） |
| `third_party/iPlug2/…` | VST2/VST3 ラッパ（レイテンシ報告・オフライン検出は実装済み） |

### iPlug2 が既に提供していること（確認済み）

- VST2: `mAEffect.initialDelay = config.latency`（`IPlugVST2.cpp:149`）／`IPlugVST2::SetLatency()` は `initialDelay` 更新後に `audioMasterIOChanged` を送信（`:224-229`）
- VST2: `audioMasterGetCurrentProcessLevel == kVstProcessLevelOffline` → `SetRenderingOffline()`（`:970-973`）
- VST3: `getLatencySamples()`（`IPlugVST3_Processor.h:56`）、`setupProcessing → OnReset()`（`IPlugVST3_ProcessorBase.cpp:218-231`）、`processMode == kOffline → SetRenderingOffline()`（`:269-271`）
- VST3/VST2 バイパス時の補償遅延線 `mLatencyDelay`（`IPlugProcessor.cpp:446-453, 497-503`）

→ プラグイン側は `GetLatency() / SetLatency() / GetRenderingOffline() / SetTailSize()` を正しく使えばよい。

---

## 2. 遅延の定式化（症状 1 の核心）

記号（48 kHz, `zc = sr/100 = 480`）:

| 記号 | 意味 | 算出箇所 |
|---|---|---|
| `B` | ワーカー 1 処理ブロック長（フレーム） | `WorkerClient::calculateBlockFrames()`（`WorkerClient.cpp:303-310`） |
| `P` | 出力リングのプレフィル（ゼロ数） | `latencyFrames_ = B*2` → `outputRing_.pushZeros()`（`WorkerClient.cpp:535, 550`） |
| `CF` | Python 側解析ウィンドウの crossfade | `rvc_worker.py:117` |
| `SB` | 実 SOLA overlap = `min(CF, 40 ms)` | `rvc_worker.py:120` |
| `S` | SOLA 検索範囲 = 10 ms = `zc` | `rvc_worker.py:122` |
| `T` | 1 ブロックの推論時間（`inferMs`） | 共有メモリ offset 56（`WorkerClient.cpp:504`） |
| `Lrep` | DAW に報告するレイテンシ | `CalculateLatencyFrames()` = `2B`（`RVCRealtime.cpp:462-468`） |

### 2.1 Python チェーンのサンプルアラインメント

`rvc_worker.py:136` で解析ウィンドウ長は

```
W = extra + CF + S + B
```

`rvc_worker.py:142-143` で

```
skip_head     = extra / zc            # 10 ms frame 単位
return_length = (B + SB + S) / zc
```

`infer/module/models.py:658-672`（`SynthesizerTrnMs256NSFsid::infer`）は先頭 `skip_head` フレームを切り、`return_length` フレームを返す。
よって n 番目の pop（末尾が絶対入力インデックス `nB`）が返す音声は

```
[ nB − (CF + S + B) ,  nB − (CF + S) )
```

であり、**Python 側の算法遅延は `CF + S`**（`extra` は `skip_head` で相殺され遅延にならない）。
さらに `infer_wav[:B]`（`rvc_worker.py:253`）しか返さないため、ウィンドウ末尾 `CF − SB` フレームは **計算だけして捨てられている**。

### 2.2 リング全体の実効群遅延

出力リングが枯れない限り push/pop 速率はともに実時間なので

```
Lactual = P + (CF + S) = 2B + CF + S
```

**報告値 `Lrep = 2B` は `CF + S` だけ不足**。既定値（Block 130 ms / Crossfade 80 ms / 48 kHz）では

```
Lrep    = 12480 samples = 260 ms
Lactual = 12480 + 3840 + 480 = 16800 samples = 350 ms      ← 常に 90 ms 不足
```

### 2.3 リアルタイム可能性条件とバックログ発散（1〜2 秒の主因）

`processOneBlock()`（`WorkerClient.cpp:459-471`）は `inputRing_.readable() >= B` のときだけ `B` フレームをポップし、`WaitForSingleObject(responseEvent)` で `T` だけブロックする。

| 条件 | 挙動 |
|---|---|
| `T < B` | pop は入力到着に律速。リングレベルは `0..B` に保たれ遅延は `2B + CF + S` で安定 |
| `T > B` | サイクル時間が `T` に律速。**入力リングはサイクル毎に `T − B` ずつ成長 → 遅延発散**。出力リング（`2B`）は逆に枯れてゼロ埋めが混入 |

入力リング容量は `kRingCapacity = 1u << 20`（`WorkerClient.hpp:60-62`）= 1,048,576 float ≒ **48 kHz で 21.8 秒**。
`pushInput()` の破棄（`droppedBlocks_`, `WorkerClient.cpp:267-275`）はここが満杯になるまで起きない。
したがって **推論がブロック長より少し遅いだけで、遅延は破棄が出るまで数秒単位で増え続ける**。
DAW は `Lrep` 分しか補正しないため、聴感上「このトラックだけ 1〜2 秒遅れる」になる。これが症状 1 の主因。

### 2.4 なぜ `T > B` になりやすいか

1 サイクルで解析する音声長は `W = extra + CF + S + B`。既定 `extra_ms = 2000`（`RVCRealtime.cpp:155`）なら `W ≒ 2.34 s` を **130 ms ごとに**再計算する。
HuBERT 特徴量抽出（`rtrvc.py:242`）＋ RMVPE ＋ vocoder の計算量は実時間の約 18 倍に相当し、中級 GPU では `T > B` は普通に発生する。
UI の `%.0f ms / %.0f drop`（`RVCRealtime.cpp:409-410`）の `inferMs` が `Block` を超えていれば即この状態。

### 2.5 遅延予算表（48 kHz, Crossfade = 80 ms, S = 10 ms）

| Block | `B` | 報告 `2B` | 実際 `2B+CF+S` | 不足分 |
|---:|---:|---:|---:|---:|
| 20 ms | 960 | 1920 (40 ms) | 6240 (130 ms) | 90 ms |
| 60 ms | 2880 | 5760 (120 ms) | 10080 (210 ms) | 90 ms |
| **130 ms（既定）** | 6240 | 12480 (260 ms) | 16800 (350 ms) | **90 ms** |
| 250 ms | 12000 | 24000 (500 ms) | 28320 (590 ms) | 90 ms |
| 1000 ms | 48000 | 96000 (2 s) | 100320 (2.09 s) | 90 ms |

（Crossfade 10 ms なら不足分 20 ms、100 ms なら 110 ms。）


---

## 3. 症状 1（トラックだけ 1〜2 秒遅れる）— 解決案

### 案 A（必須・低リスク）報告レイテンシと dry delay を `2B + CF + S` に修正

現在 `CalculateLatencyFrames()` は `2B` のみを返す（`RVCRealtime.cpp:462-468`）。
**遅延の正解は WorkerClient 側が持っている**（`B`, `CF`, `S`, `P` は `calculateBlockFrames()` / `rvc_worker.py` と同一式）ので、単一の計算関数に集約して Plugin 側が参照する。

`WorkerClient.hpp` に追加:

```cpp
    // 報告すべき総遅延（フレーム）。プレフィル P + Python 算法遅延 (CF + S)
    uint32_t totalLatencyFrames() const noexcept
    {
        return latencyFrames_.load(std::memory_order_relaxed)
             + crossfadeFrames() + searchFrames();
    }
    uint32_t crossfadeFrames() const noexcept;   // round(crossfadeMs/1000*sr/zc)*zc
    uint32_t searchFrames() const noexcept;      // max(1, floor(sr/100))
```

`WorkerClient.cpp` 側（`calculateBlockFrames()` と同一の `zc` 定義を使う）:

```cpp
namespace { uint32_t zcOf(double sr) { return static_cast<uint32_t>(std::max(1.0, std::floor(sr / 100.0))); } }

uint32_t WorkerClient::crossfadeFrames() const noexcept
{
    const double sr = sampleRate_.load(std::memory_order_relaxed);
    const uint32_t zc = zcOf(sr);
    return static_cast<uint32_t>(std::round(parameters_[kParamCrossfadeMs].load(std::memory_order_relaxed)
                                            / 1000.0 * sr / zc) * zc);
}
uint32_t WorkerClient::searchFrames() const noexcept { return zcOf(sampleRate_.load(std::memory_order_relaxed)); }
```

`RVCRealtime::OnReset()` / `OnParamChange(kBlockMs | kCrossfadeMs)` では自前計算をやめてこれを使う:

```cpp
    const int latency = static_cast<int>(mWorker.totalLatencyFrames());
    mTargetDelayFrames.store(latency, std::memory_order_relaxed);
    SetLatency(latency);
    SetTailSize(latency);          // 案 D を参照
```

`config.h` の `PLUG_LATENCY 12480` はサンプルレート非依存の固定値なので、VST2 で最初に scan される値と実値がずれる。OnReset で再計算されるため実害は小さいが、**コメントで「48 kHz・Block 130 ms 假定の初期値」と明記**すべき。

効果: 常に 90 ms（最大 110 ms）の固定ずれが解消。dry/wet の位相も一致（同じ値を `mDryDelay` に使っているため、`RVCRealtime.cpp:370-372` はそのまま正しい）。

### 案 B（必須）バックログ発散の防止＝遅延を一定に保つ強制リアンカー

`threadMain()` のサイクルで `inputRing_` レベルを監視し、目標より大きければ**最も古い入力を捨てて遅延を `Lrep` に固定**する。リング容量も 2^20 から意味のある値（例 `8 * B`）に縮小する。

`WorkerClient.cpp::threadMain()`（`processOneBlock()` 呼び出し直前）:

```cpp
        // 推論がリアルタイムに追いつかない場合、古い入力を捨てて群遅延を一定に保つ。
        // 放置すると遅延が毎サイクル (T - B) ずつ成長し、DAW の補正が効かなくなる。
        const uint32_t B = blockFrames_.load(std::memory_order_relaxed);
        const std::size_t limit = static_cast<std::size_t>(B) * 2;      // = プレフィル P と同じ
        const std::size_t excess = inputRing_.readable() > limit ? inputRing_.readable() - limit : 0;
        if (excess > 0) {
            discardInput(excess);                 // SpscFloatRing::pop(nullptr, excess) もしくはない临时 buffer で pop
            outputRing_.pop(nullptr, excess);     // 出力側も同数捨てて総 content を一定に保つ
            droppedBlocks_.fetch_add(1, std::memory_order_relaxed);
        }
```

`SpscFloatRing` に `discard(count)`（read ポインタだけ進める）を追加するのが綺麗。
この処理は「クリック／一瞬の早戻し」を起こすが、**遅延が増え続けて数秒ずれるより遥かにまし**であり、実時間プラグインの標準的な挙動。

併せて `kRingCapacity` を `1u << 20` → `1u << 15`（32768 f）等に縮小すると、破棄が早く検知でき、メモリも減る。

### 案 C（実運用で最重要）推論スループットを確保する

1. **Block の自動下限**: `inferMs` を計測済みなら、`B >= 1.3 * inferMs` を満たすよう `blockFrames_` を引き上げる（`configVersion_` を上げてワーカー再構築）。UI に「Block がこの GPU に対して小さい」と警告表示。
2. **Context（`extra_ms`）の既定値を 500〜1000 ms に**。コストは `(extra+CF+S+B)/B` 倍なので、2000→500 ms で約 4 倍軽い。品質は F0/HuBERT の文脈が減る分だけ低下するが、`T < B` を満たさなければ実用に耐えない。
3. **案 C-3: 解析ウィンドウの過剰確保を修正**（`rvc_worker.py:136`）。現状は `return_length` が使う範囲より `CF − SB` フレーム長く確保・再解析している。

```python
        # 実際必要なウィンドウは extra + sola_buffer + sola_search + block
        total_frames = self.extra_frame + self.sola_buffer_frame + self.sola_search_frame + self.block_frame
```

   これにより (a) 無駄な GPU 計算が減り `T` が下がる、(b) Python 算法遅延が `CF + S` → `SB + S`（最大 50 ms）に縮小する。
   ※ 変更した場合は案 A の式も `SB + S` に合わせる（`crossfadeFrames()` を `min(CF, 4*zc)` に）。
4. F0 を `rmvpe` → `pm`/`fcpe` に下げる選択肢、`is_half`（整合包側の判定）確認、formant 変更に伴う CUDA Graph 再キャプチャ（`rvc_graph` key に `return_length2` が含まれる: `rtrvc.py:307-320`）は最初の数ブロックだけ遅い、点も UI に注記。

### 案 D（必須）末尾 tail を報告する

`SetTailSize()` を呼んでいない（既定 0）。VST3 では `getTailSamples()`（`IPlugVST3.h:83`）が 0 を返し、**再生末尾でパイプラインに残った `L` サンプルが捨てられる**。
`SetLatency(latency)` と同じ箇所で `SetTailSize(latency)` を呼ぶ（VST2 は `initialDelay` 分を多くのホストが自動的に延長するが、VST3 はこの報告が必須）。

### 案 E（中リスク）ランタイムのレイテンシ変更方針

Block / Crossfade 変更は `SetLatency()` を呼ぶが、**VST3 ホストは `getLatencySamples()` を再取得する契機を持たない**（iPlug2 にも通知機構がない）。VST2 は `audioMasterIOChanged`（`IPlugVST2.cpp:228`）で通知される。
対策案:

- **E-1（推奨）**: レイテンシをセッション中に固定化する。具体的には「Engine ON 中に Block/Crossfade を変えたら Engine を OFF→ON にしないと適用されない」扱いにし、UI でロック or 警告。
- **E-2**: 報告値だけ最大値（例: Block 最大時の `2Bmax + CF + S`）に固定し、内部の dry delay / prefill をその最大値に合わせる。パラメータを変えても `Lrep` は不変になり、DAW 補正はずれない（引き換えに常時最大遅延）。
- **E-3**: VST3 で `setActive(false)/setupProcessing` 時にのみ再計算する（現在は `OnReset()` が呼ばれるたびに `SetLatency` している）。

### 案 F（品質）エンジン起動／エラー復帰時の段差

`mActiveBlend` は 2048 フレームで 0→1 に ramp する（`RVCRealtime.cpp:351, 373`）が、この ramp 中は **「遅延なしドライ」に「遅延あり処理音」を重ねる**ことになり、くせ／フラムとして知覚される。
`mActiveBlend` の ramp 中にドライ側も `mDryDelay`（遅延済み）へ切り替える、あるいは ramp 前に一度 `mDryWritePosition` を prime してから blend を開始する方が位相が揃う。


---

## 4. 症状 2（オフラインレンダリングで無音）— 解析

### 4.1 無音になる機構（コードレベル）

オフライン（書き出し／フリーズ）では `process()` が **壁時計より速く**連続で呼ばれる。本プラグインは壁時計前提のパイプラインなので、次の順に破綻する。

1. レンダリング開始直後、Python worker はまだモデルロード中（数秒〜十数秒）。`mWorker.isReady() == false` なので `passthrough()` で**ドライ音がそのまま出る**（`RVCRealtime.cpp:349-354`）。
2. 数十コール後に `isReady()` になる。この瞬間 `outputRing_` には `2B`（0.26 秒分）のゼロ・プレフィルだけ（`WorkerClient.cpp:548-550`）。
3. レンダリングスレッドは毎コール `nFrames` を push し、`popOutput()` で `nFrames` を受け取ろうとする。ワーカーは実時間（またはそれ以下）の速度でしか `B` ずつしか供給できないため、**プレフィル 0.26 秒が数コールで枯れる**。
4. 枯れた後 `popOutput()` は 0 を返し、`mWetOutput` はゼロ埋め（`RVCRealtime.cpp:364-366`）。既定 Mix = 100 % なので

   ```cpp
   processedL = dry * (1 - mix) + wet * mix = 0 * ... + 0 * 1 = 0   // → 無音
   ```

   `mActiveBlend` は 1 へ ramp するので（`:373, 383`）**以降は完全に無音**。これが報告された症状。
5. 同時に `inputRing_`（21.8 秒分）が溢れ、`pushInput()` が入力を破棄し始める（`droppedBlocks_` 増加）。仮に出力が間に合っても、変換結果は途中が欠落した不正な音声になる。
6. ワーカーが間に合わず `WaitForSingleObject` がタイムアウトすると `status = ERROR` → `stopWorker()` → Python 再起動・モデル再ロード（`WorkerClient.cpp:486-491, 575-580`）。レンダリング中はこれの往復になり、さらに無音区間が増える。
7. `SetTailSize()` が未呼び出し（tail = 0）なので、たとえ間に合っても**末尾 `L` サンプル分（既定 350 ms）が切り捨てられる**。

### 4.2 設計上の欠陥の要約

| 欠陥 | 箇所 |
|---|---|
| `GetRenderingOffline()` を一度も参照していない（iPlug2 が VST2/VST3 両方で設定済みなのに未使用） | `RVCRealtime.cpp` 全体 |
| リングが枯れたときの「wet をゼロで埋める」唯一の挙動（dry fallback がない） | `RVCRealtime.cpp:364-366` |
| `pushInput()`／`popOutput()` が非同期・非ブロッキング専用で、ブロッキング版 API が存在しない | `WorkerClient.cpp:267-282` |
| tail 未報告 | `RVCRealtime.cpp:272-282` |
| ワーカー再起動（configVersion）がレンダリング中に走ると ring がリセットされ、位置が飛ぶ | `WorkerClient.cpp:525-541` |

---

## 5. 症状 2 — 解決案

### 案 G（本命）オフライン時は「同期駆動（ブロッキング）」パスに分岐する

`ProcessBlock()` の冒頭で `GetRenderingOffline()` を調べ、**レンダリングスレッドをワーカー速度に同期させる**。オフラインは遅くてよい（DAW は進行バーを出す）のでブロッキングは許容される。

`WorkerClient.hpp` に追加:

```cpp
    // offline render 用: 全て書き切るまで待つ。false = worker 停止/エラー/タイムアウト
    bool pushInputWait(const float* samples, std::size_t count, uint32_t timeoutMs) noexcept;
    // count フレームが溜まるまで待つ。返り値は実際に読めた数（< count なら失敗）
    std::size_t popOutputWait(float* samples, std::size_t count, uint32_t timeoutMs) noexcept;
    bool waitReadyWait(uint32_t timeoutMs) noexcept;   // モデルロード待ち
```

`WorkerClient.cpp` 実装例（SPSC の producer/consumer の役割は保ったまま、単に poll するだけなので lock free 設計は壊れない）:

```cpp
bool WorkerClient::pushInputWait(const float* const samples, const std::size_t count, const uint32_t timeoutMs) noexcept
{
    std::size_t offset = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (offset < count) {
        if (stopRequested_.load(std::memory_order_acquire)) return false;
        const int st = status_.load(std::memory_order_acquire);
        if (st == kStatusError) return false;
        if (!isReady()) { std::this_thread::sleep_for(std::chrono::milliseconds(20)); continue; }
        offset += inputRing_.push(samples + offset, count - offset);
        if (offset < count) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (std::chrono::steady_clock::now() > deadline) return false;
    }
    return true;
}

std::size_t WorkerClient::popOutputWait(float* const samples, const std::size_t count, const uint32_t timeoutMs) noexcept
{
    std::size_t got = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (got < count) {
        if (stopRequested_.load(std::memory_order_acquire)) break;
        if (!isReady()) break;                        // 復帰不可 → 呼び出し側で dry fallback
        got += outputRing_.pop(samples + got, count - got);
        if (got < count) std::this_thread::sleep_for(std::chrono::milliseconds(2));
        if (std::chrono::steady_clock::now() > deadline) break;
    }
    return got;
}
```

`RVCRealtime::ProcessBlock()` の分岐（要点）:

```cpp
    // 上の downmix ループ（mMonoInput 充填）の直後に置くこと
    const bool offline = GetRenderingOffline();
    bool wetValid = true;                       // 案 H の dry 退避判定に使う
    if (offline) {
        // レンダリング時はワーカーが追いつくまで待つ（= 実時間以下で進行）
        if (!mWorker.waitReadyWait(240000)) { passthrough(); return; }   // モデルロード待ち
        if (!mWorker.pushInputWait(mMonoInput.data(), nFrames, 120000)) { passthrough(); return; }
        const size_t wetRead = mWorker.popOutputWait(mWetOutput.data(), nFrames, 120000);
        wetValid = (wetRead == static_cast<size_t>(nFrames));
        std::fill(mWetOutput.begin() + wetRead, mWetOutput.begin() + nFrames, 0.0f);
    } else {
        mWorker.pushInput(mMonoInput.data(), nFrames);
        const size_t wetRead = mWorker.popOutput(mWetOutput.data(), nFrames);
        std::fill(mWetOutput.begin() + wetRead, mWetOutput.begin() + nFrames, 0.0f);
    }
```


### 案 H（必須・低リスク）無音ガード: 出力が枯れたらドライへ退避

実時間・オフライン両方に効く安全網。`wetRead == 0`（あるいは小さい）のときは**ゼロを Mix するのではなく passthrough に戻す**。

```cpp
    if (wetRead == 0) {                 // 音声が出ていない区間を無音にしない
        mDryWritePosition = (mDryWritePosition + nFrames) % maxDelay;  // 位置だけ進める
        mActiveBlend = 0.0f;
        passthrough();
        return;
    }
```

（`wetRead < nFrames` の部分欠損時は、欠損部分を dry で埋めるか、SOLA でつなぐ。）
これで症状 2 の「全面的な無音」は少なくとも「変換前の音が出る」に変わる（正しくは案 G で解決する）。

### 案 I（推奨）オフライン時はパラメータをオフライン向けに切り替える

オフラインは遅延自由度が効かない（DAW が `Lrep` を先に補正している）ので、**報告レイテンシは変えずにスループットだけ上げる**のが安全。

- `blockMs` を一時的に大きく（例 500〜1000 ms）、`extraMs` を小さく（例 500 ms）して `T ≪ B` を作る。ただし `SetLatency()` は**レンダリング開始前に確定した値**を使い続ける（途中変更しない）。
- あるいは Python 側に **オフライン専用モード**（`rvc_worker.py` に `--offline`）を追加し、`infer/modules/vc/pipeline.py` 系のかたまり推論（ウィンドウ重複なし）を使う。実時間チェーンは 1 ブロックごとに `extra` 分を再解析するため、オフラインでは約 18 倍無駄な計算をしている。かたまり推論なら書き出しは数倍〜十数倍速くなる。

### 案 J（頑健性）ホストがオフラインフラグを立てない場合の検出

Studio One など一部ホストの「ミックスダウン書き出し」は VST2 の `kVstProcessLevelOffline` を返さない／VST3 でも `processMode = kRealtime` のまま可能性がある。その場合は次のヒューリスティックで補う。

```cpp
    // process() 間の sample 進行と壁時計の比較。1 秒あたり 1.5 倍以上進んだら offline 扱い
    const double nowMs = 1000.0 * std::chrono::duration_cast<...>::count();
    mWallMsAccum += nowMs - mLastWallMs;  mSampleAccum += nFrames;
    const bool fast = (mSampleAccum * 1000.0) > 1.5 * GetSampleRate() * mWallMsAccum;
```

UI にも「RENDER MODE」表示（または `kEngine` の隣に Offline トグル）を置き、挙動をユーザーが確定できるようにすると安全。

### 案 K（必要）ブロッキング待機のキャンセル可能性

ブロッキングしたレンダリングスレッドから安全に離脱できることが必須。

- 待機はすべて `stopRequested_` を見る（上記実装済み）
- 待機ループは短時間（≤ 20 ms）に分けて `ProcessData` 呼び出し間ごとに host の中止要求を反映
- `OnActivate(false)` / デストラクタで `setEnabled(false)` を呼び、`WorkerClient` を確実に止める
  （現状 `~WorkerClient()` は `stopRequested_` を立てるだけ。`ProcessBlock` がブロッキング中にプラグインがアンロードされるとハングしうる）

### 案 L（併用推奨）オフラインでレイテンシ位置をずらさないための注意

- DAW 側で PDC がオフだと、そもそも先頭 `L` サンプル分が読まれず出力が `L` 分後ろにずれる（症状 1 と同じ見た目の原因になる）。書き出し時は PDC ON を前提に、**案 D の tail 報告**で末尾を回収する。
- ループ再生／セクションループでは、パイプラインに `L` 分の音がまだ残ったままテイクが始まるため先頭が化ける。これは実時間側でも同様で、`OnReset()` で `inputRing_`/`outputRing_` を clear する処理を追加すると改善する（現状 clear は ready 遷移時のみ、`WorkerClient.cpp:548-549`）。

---

## 6. その他の所見（今回報告の症状に直接は効かないが要修正）

| # | 箇所 | 内容 |
|---|---|---|
| a | `WorkerClient.cpp:548-550` | `inputRing_.resetUnsafe()` を worker スレッドで実行しているが、audio thread は `isReady()` が false の間のみ push する（`RVCRealtime.cpp:349-350`）ため結果的に安全。ただし ready 遷移の数十 µs で競合する可能性は残る。ring を「生成時に 0 で満たし、ready 後に swap」する形にすると確実 |
| b | `IPlugProcessor::SetLatency()` → `NChanDelayLine::SetDelayTime()`（`NChanDelay.h:26-32`）は `Resize` + `memset` を行う。VST3 では `OnParamChange()` が**オーディオスレッド**で呼ばれるため RT セーフでない。レイテンシ変更を `OnReset()` に限定すべき（案 E-1/E-3） |
| c | `RVCRealtime.cpp:291` の `mWorker.setParameter()` は `kEngine` を含む全パラメータを worker に送るが、worker 側の `kParamEngine` は `setEnabled()` とは別系統（`OnParamChange(kEngine)` で `setEnabled` している）で、状態が二重化している |
| d | `RVCRealtime.cpp:391` の追加チャンネルコピー `outputs[channel & 1]` は、`outputs[0..1]` が別バッファである前提。iPlug2 scratch 経由なので実害ないが、`nOut > 2` は現状の `PLUG_CHANNEL_IO "1-1 1-2 2-2"` では発生しない |
| e | `RVCRealtime.cpp:344` のガード `nFrames > mMonoInput.size()` で passthrough する。scratch 最低値は 131072（`:472`）だが、DAW がそれを超える block（オフラインで 1 M など）を送ると**ドライ音に戻る**＝症状 2 と同じ見た目になる。オフライン分岐では動的に拡張すべき |
| f | `mDryDelay` 容量は `sampleRate * 4`（`:475`）。`Lrep` 最大は Block 1000 ms で約 2.09 s なので現状は足りるが、`Lrep` 式変更に伴い `2 * maxLatency` 等に再計算した方が安全 |
| g | `WorkerClient.cpp:486` のタイムアウト `max(5000, blockMs * 8)`。Block 20 ms なら 5 s。初回の CUDA graph キャプチャ（`rtrvc.py:307-320`）は数秒かかることがあり、prewarm 済みでも `Block` によっては誤タイムアウト → worker 再起動ループに落ちうる |
| h | `rvc_worker.py:177` で `len(audio) != block_frame` なら例外。`blockFrames_` は C++ 側計算（`sampleRate_` は `uint32_t` に切り捨て、`WorkerClient.cpp:476`）で、Python 側は JSON の `sample_rate`（整数化、`:335`）を使う。44.1 kHz 等は一致するが、44100.01 のような小数サンプルレートで不整合の余地あり |
| i | `droppedBlocks_` の単位が不一致。`pushInput()` は「ブロック」ではなく「フレーム数」で増やす（`:273`）のに UI 表示名は drop（ブロック）。**症状 1 の診断を誤らせる**ので、dropped frames と RT 超過率を別々に表示すべき |
| j | UI の `OnIdle()` が `mWorker.statusText()` を毎回コピー（mutex + string）。軽いだが 30 fps で不要 |
| k | `tools/vst2_smoke.cpp:97` は `params == 12` を期待。`kNumParams` は 12 で一致しているが、レイテンシ関連の自動テストがない（次章で追加推奨） |


---

## 7. 修正の優先順位と実施手順

| 順位 | 案 | 内容 | 効果 | 工数 | リスク |
|---:|---|---|---|---|---|
| 1 | **B** | 入力リングのバックログ強制リアンカー＋リング容量縮小 | 症状 1（1〜2 秒のドリフト）を即時に止める | 小 | 低（音声が一瞬早戻しになる） |
| 2 | **A + D** | 報告レイテンシを `2B + CF + S` に、dry delay と tail を同期 | 症状 1 の固定 90 ms ズレと末尾欠落を解消 | 小 | 低 |
| 3 | **C-2/C-3** | `extra_ms` 既定 500 ms、Python のウィンドウ過剰確保を修正 | `T` が下がり `T < B` が成立しやすくなる（症状 1 の温床を断つ） | 小〜中 | 品質（文脈短）に注意 |
| 4 | **G + H** | オフライン・ブロッキングパス＋無音ガード | 症状 2 を解消（変換された書き出しが得られる） | 中 | ブロッキング中の中止処理を必ず実装 |
| 5 | **C-1** | `inferMs` に応じた Block 自動下限＋UI 警告 | 環境依存の破綻を防ぐ | 中 | レイテンシ変化＝案 E と併用必須 |
| 6 | **E** | レイテンシのランタイム変更方針（固定 or 最大値報告） | 補正の取り違え防止 | 小〜中 | UX 変化 |
| 7 | **J, K, L** | オフライン検出の補完、キャンセル、リング clear | 安定性 | 中 | 低 |
| 8 | 6 章 (a)〜(k) | 軽微修正（RT 安全、診断表示、ガード） | 保守性 | 小 | 低 |

### 具体的なパッチの当て場所（ファイル単位）

- `src/WorkerClient.hpp` / `src/WorkerClient.cpp`
  - `crossfadeFrames()` / `searchFrames()` / `totalLatencyFrames()` 追加（案 A）
  - `latencyFrames_` = `blockFrames_ * 2` のまま（プレフィル `P`）→ `totalLatencyFrames()` が `P + CF + S` を返す
  - `SpscFloatRing::discard()` + `threadMain()` のリアンカー（案 B）
  - `pushInputWait()` / `popOutputWait()` / `waitReadyWait()`（案 G）
  - `clearRings()`（`OnReset()` から呼ぶ、案 L）
- `src/RVCRealtime.cpp`
  - `OnReset()`（`:272-282`）: `SetLatency(mWorker.totalLatencyFrames())` / `SetTailSize(same)` / `mTargetDelayFrames` 反映
  - `OnParamChange(kBlockMs | kCrossfadeMs)`（`:315-319`）: 同上＋案 E の方針適用
  - `ProcessBlock()`（`:322-392`）: `GetRenderingOffline()` 分岐、枯れ時 dry fallback（案 H）
  - `CalculateLatencyFrames()`（`:462-468`）: 削除 or `mWorker.totalLatencyFrames()` のラッパに
- `worker/rvc_worker.py`
  - `total_frames` を `extra + sola_buffer + sola_search + block` に（案 C-3）
  - （任意）`--offline` モードでかたまり推論（案 I）
- `config.h`
  - `PLUG_LATENCY` は「48 kHz・Block 130 ms の初期値」であることをコメント化（案 A 末尾）

---

## 8. 検証手順（修正前後で必ず測る）

### 8.1 推論スループットの計測（症状 1 の前提条件確認）

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\test-worker.ps1 `
  -RvcRoot "D:\path\to\RVC-package" -Model "D:\path\to\model.pth" -Index "D:\path\to\model.index"
```

`rvc-worker-smoke` が `infer_ms=` を出力する（`tools/worker_smoke.cpp:86-92`）。
**判定基準: `infer_ms < Block[ms]` でなければバックログ発散は必ず起きる。** 例: `infer_ms = 180` なら Block ≥ 240 ms が必要（案 C-1 の下限ロジックはこれ）。

### 8.2 レイテンシの bit-exact 検証（DAW 不要）

`tools/vst2_smoke.cpp` を拡張して impulse を入れ、出力 impulse の位置が報告値と一致することを確認する。

```cpp
    // 1) 十分に長い無音 + 先頭 impulse を N ブロック流す
    // 2) effGetInfo / mAEffect.initialDelay (= 2B+CF+S 期待) と、
    //    出力側で energy が最大のインデックス offset を比較
    //    assert(offset == reportedLatency)
```

Python 側も含めた端到端検証は `tools/worker_smoke.cpp` を拡張:
`pushInput()` 直後に impulse を置き、`popOutputWait()` で受け取った impulse 位置が `P + CF + S` であることを assert する。

### 8.3 オフラインレンダリングの検証

- Studio One: トラックにプラグイン → Engine ON → READY を確認 → 「Mixdown Export」→ 波形が無音でないこと／変換されていること
- Reaper（VST3）: `processMode = kOffline` 経路の確認。Rendering → Offline で試す
- Steinberg validator は通っていることを再確認: `scripts\test-all.ps1 -SkipWorker`
- レンダリング進行が `audio_len × T/B` 程度で完了すること（ブロッキングが効いている証拠）
- レンダリング途中でプラグインを無効化／プロジェクトを閉じてもハングしないこと（案 K）

### 8.4 実時間再生の検証

- 生ギター／クリックを録音したトラックに本プラグインを挿し、**プラグインなしトラックと重ねて位相を拡大表示** → ズレが 0 サンプル（±1 サンプル許容）であることを確認
- 再生開始から 1 分／5 分後に同じ測定を繰り返し、**遅延が成長していない**ことを確認（案 B の効果判定）
- UI の `drop` が増えていないこと（案 C の効果判定）

---

## 9. 付録: 症状別の診断チェックリスト

**症状 1（遅れ）の切り分け**

1. UI の `x ms / y drop` の `x`（= `inferMs`）が Block を超えているか？ → 超えていれば **案 B + C** が本命（報告値の誤差だけではない）
2. `inferMs < Block` なのに固定分ずれるか？ → `CF + S` 未計上（**案 A**）
3. Mix < 100 % で二重に聞こえるか？ → dry delay と wet delay の不一致（**案 A**）
4. Block / Crossfade を変えた後にずれが変わるか？ → VST3 でホストが再取得しない（**案 E**）

**症状 2（無音）の切り分け**

1. 書き出し冒頭だけドライ音、以降無音 → 4.1 の 2〜4（**案 G + H**）
2. 全体がドライ音のまま → `isReady()` になる前にレンダリング完了（モデルロード待ちが無い）**案 G の `waitReadyWait`**
3. 末尾 0.3 秒程足りない → tail 未報告（**案 D**）
4. 書き出しが異常に遅い／ホストがタイムアウト → `T` に対する待機時間設計（**案 I, K**）

**共通**

- `%TEMP%\RVCRealtime\logs\instance_*.json.log` に Python 側 traceback、`.process.log` に stdout（`耗时：特徴=…索引=…音高=…模型=…`）が残る（`rvc_worker.py:357-364`）。ここを見れば `T` の内訳（HuBERT / index / F0 / model）が直接わかる — 症状 1 の主因確認に最適。


---

## 10. 適用済みの実装（本レポートの修正を反映した内容）

以下をこのリポジトリに実装した。各案の番号は本章対応。

### 変更ファイル一覧

| ファイル | 変更 |
|---|---|
| `src/SpscRing.hpp` | `discard(count)` を追加（消費者側のみの操作＝SPSC 安全）。`resetUnsafe()` は「オーディオ側が idle のときだけ」を使う旨を明記 |
| `src/WorkerClient.hpp` / `.cpp` | 遅延の一元計算（`plannedBlockFrames` / `plannedPrefillFrames` / `plannedCrossfadeFrames` / `plannedSearchFrames` / `plannedLatencyFrames`）、Block 自動下限、バックログ監視、ブロッキング API（`pushInputWait` / `popOutputWait` / `waitUntilReady`）、リング flush（`requestStreamReset` / `flushStream`）、オーディオ側ゲート（`enterAudioSection` / `leaveAudioSection`）、破棄フレーム数とリアルタイム超過フラグの分離カウント、リング容量 `2^20 → 2^18`、JSON に実効 block_ms を書く、タイムアウトは実効 block 基準（下限 8 s）、C++/Python の丸め一致 |
| `src/RVCRealtime.h` / `.cpp` | `OnReset()` で `ApplyLatency()`（`SetLatency` + `SetTailSize` + dry delay）と `requestStreamReset()`、Block/Crossfade/Context 変更時の ENGINE 停止（案 E-1）、`ProcessBlock()` のオフライン分岐（案 G）、枯れ時の dry フォールバック（案 H）、wall-clock 比較ヒューリスティクス（案 J）、blend を遅延済み dry と組み合わせる（案 F）、offline 時の scratch 拡張（6-e）、dry delay line のサイズ根拠（6-f）、UI に推論 ms／破棄フレーム／報告遅延／自動引き上げ表示 |
| `worker/rvc_worker.py` | 解析ウィンドウを `extra + sola_buffer + search + block` に縮小（案 C-3）、RMVPE/FCPE 必要窓による自動扩张ガード、`quantize_frames()`（C++ の `std::round` と同一の丸め）、chain delay を Ready 表示に追加 |
| `config.h` | `PLUG_LATENCY 12480 → 9120`（既定値の実測対応値、コメントで OnReset 再計算を明記） |
| `tools/vst2_smoke.cpp` | `AEffect::initialDelay == 9120`（48 kHz・既定 Block/Crossfade）の検証を追加 |
| `tools/worker_smoke.cpp` | impulse を流して実測群遅延と報告遅延を比較（乖離が block/2 超で失敗）、`prefill / reported_latency / measured_deviation / dropped frames` を表示 |
| `tools/latency_check.cpp`（新規） | 遅延計算の検算。複数サンプルレートで `reported == prefill + SOLA + search`、`block+zc <= prefill <= 2*block`、量子化が RVC チェーン定義と一致することを検証 |
| `CMakeLists.txt` | 新ターゲット `rvc-latency-check` |
| `scripts/test-all.ps1` | `rvc-latency-check` をビルドして実行（GPU 不要の回帰テスト） |
| `README.md` / `README.en.md` / `resources/README.txt` | 新しい遅延式・既定 Context 1000 ms・Block 自動引き上げ・ENGINE 入れ直し・オフライン書き出しの挙動を追記 |

### 新しい遅延の定義（48 kHz）

```
zc      = max(1, sr/100)                        = 480
B       = quantize(Block)                        (既定 130 ms → 6240)
SOLA    = min(quantize(Crossfade), 4*zc)         (既定 80 ms → 1920 = 40 ms)
S       = zc                                     (480 = 10 ms)
P       = B + clamp(max(zc, 1.2*inferMs), zc, B) (初回 = 6720)
L       = P + SOLA + S                           (初回 = 9120 = 190 ms)
```

`SetLatency(L)`・`SetTailSize(L)`・dry 遅延ラインの遅延量・出力リングのプレフィルはすべてこの `L` から導出される。

| 設定 | 変更前 報告 / 実際 | 変更後 報告 = 実際 |
|---|---|---|
| 48 kHz / Block 130 / CF 80 | 12480 (260 ms) / 16800 (350 ms) | 9120 (190 ms) |
| 48 kHz / Block 20 / CF 80 | 1920 (40 ms) / 6240 (130 ms) | 3840 (80 ms) |
| 44.1 kHz / Block 130 / CF 80 | 11466 / 15477 | 8379 (190 ms) |

（変更後の値が小さくなっているのは、案 C-3 で解析ウィンドウを適正化したため Python 側の遅延が `CF+S` → `SOLA+S`（最大 50 ms）に減ったため。）

### 実装上の判断（当初案からの差異）

1. **案 B の「出力リングからも同数捨てる」は実施しない**。`outputRing_` の消費者はオーディオスレッドであり、ワーカー側から捨てると SPSC の単一消費者前提を壊す。入力リングだけ（消費者側＝ワーカー）を `2 × B` 超過分だけ破棄して遅延の発散を止める。
2. **プレフィルは `2B` 固定ではなく `B + slack`**（slack = `max(zc, 1.2 × inferMs)`、上限 B）。制約 `P >= B + T` を推論時間の実測に基づいて満たしつつ遅延を最小化する。
3. **案 E-1 は「Block/Crossfade/Context 変更時に ENGINE を OFF にする」形で実装**。`OnReset()` 内の再同期（`SyncParametersToWorker`）では発動しないよう `mSyncingParameters` でガードした。
4. **案 I の「Python 側のかたまり（非実時間）推論モード」は未実装**。オフラインでは案 G（ブロッキング）＋案 C-1/C-3（実効 Block 引き上げ・ウィンドウ適正化）で対応する。

### この環境で実施した検証

- `scripts/prepare-dependencies.ps1` → 成功
- MSVC (VS 18 Insiders) での直接コンパイル確認
  - `src/RVCRealtime.cpp`（`VST2_API` / `VST3_API` の両方、IGraphics NanoVG エディタ込み）→ エラーなし
  - `src/WorkerClient.cpp`（/W4）→ 既存の C4324（アラインメントパディング）のみ
  - `tools/latency_check.cpp` / `tools/worker_smoke.cpp` / `tools/vst2_smoke.cpp` → ビルド成功
- `rvc-latency-check.exe` → `latency accounting OK`（48k / 44.1k / 96k で `L = P + SOLA + S` と量子化が一致）
- `python -m py_compile worker/rvc_worker.py` → 成功。チェーンサイズの不変条件（`p_len == skip_head + return_length`、F0 窓が必要窓以上）を複数構成で確認 → すべて OK

### 未実施（この環境に CMake が無いため）

`scripts/build.ps1` による VST2/VST3 DLL の実ビルドと、`test-all.ps1`（Steinberg VST3 validator 含む）の実行。ユーザー環境で以下を実行して最終確認すること。

```powershell
powershell -ExecutionPolicy Bypass -File .\scripts\test-all.ps1 -SkipWorker

# GPU 環境では実測 infer_ms と impulse 遅延検証も走る
powershell -ExecutionPolicy Bypass -File .\scripts\test-all.ps1 `
  -RvcRoot "D:\path\to\RVC-package" -Model "D:\path\to\model.pth"
```

期待値: VST2 スモークが `latency=9120`、ワーカースモークの `measured_deviation` が 0 付近（block/2 以内）、DAW 上では Block 130 ms でプラグイン遅延が約 190 ms と表示され、位相ずれが 0 サンプルになること。


---

## 11. 第 2 ラウンド：手動シンク追加とオフライン wet 消失の修正（実測報告後の対応）

実機での報告は次の 2 点だった。

1. ビルド後にも音が遅れて出る（DAW 補正を入れても残る）
2. オフライン書き出しで dry はレンダリングされるが **wet が出てこない**

### 11.1 wet が消えていた原因（1 章の 4.1 とは別の機構）

| # | 原因 | 箇所 |
|---|---|---|
| a | **オフライン判定が自前の待機時間を wall clock に含めていた。** `popOutputWait` で阻塞すると process 間隔が伸び、`サンプル進行 / 壁時計` が 1.0 前後に戻り、判定が LIVE に戻る → 非ブロッキング経路になる → 出力リングが枯れる → dry フォールバック（＝wet が消える）。LIVE と RENDER を往復するため、書き出しの大半が dry になる | 旧 `DetectOfflineRender`（window 500 ms / hysteresis 1.5-1.2） |
| b | **入力リング見張りの閾値が `2 × Block` だった。** レンダリング側は process を壁時計より速く呼ぶため、リングに大量の入力が先に溜まり、見張りが正当な入力を間引いた。結果として worker が処理する音声自体が欠落 | 旧 `threadMain` の watchdog |
| c | **tail が足りない。** パイプライン内には prefill 以外に in-flight / pending 分（最大 2 ブロック超）が残るため、`tail = latency` だけでは書き出し末尾の wet が切れる | `ApplyLatency()` |

### 11.2 修正内容

- **`src/RenderPacing.hpp`（新規）**: `RenderPacingDetector` として独立させた。
  - 計測対象から **プラグイン自身の阻塞時間を除外**（`mOwnWaitMs` を渡す）
  - 窓を 500 ms → **100 ms**、判定比 1.5（RENDER 移行）／1.3（LIVE 復帰）
  - これによりブロッキング中の見かけのレートが 1.0 に戻る現象が消え、RENDER MODE にラッチ保持される
- **`pushInputWait(..., maxPendingFrames = 0)`**: 既定で **出力プレフィル量までしか入れない**。レンダリングスレッドが worker を追い越しなくなり、見張りが発動しなくなる（＝書き出し音声の欠落が消える）。同時に worker は入力リングが常に満たされた状態で連続処理でき、スループットも上がる
- **入力見張り**: 閾値 `prefill + block/2`、超過時は **`prefill` まで戻す**（正常系では入力リング内容はプレフィル以下に保たれるため誤発動しない）
- **`SetTailSize(reported + 2 × block)`** で末尾回収を拡大
- **診断表示**: UI 最下部に `reported / chain / offset / block / queue in-out / LIVE・RENDER MODE (dry fallback ×N)` を表示。`mRenderStalls` は阻塞後に wet が取れなかった回数

### 11.3 手動シンク項目（SYNC）

パラメータ `kSyncOffset`（表示名 "SYNC" / "Sync Offset"、既定 0、範囲 **-500〜+1000 ms**、整数）を追加。

```
chain    = WorkerClient::plannedLatencyFrames()     // プラグイン内部の実遅延
offset   = SYNC[ms] * sr / 1000
reported = max(0, chain + offset)                   // SetLatency(reported)
dry 遅延量 = chain                                   // wet と常に同じ位相
tail     = max(reported, chain) + 2 * block          // SetTailSize
```

- **dry と wet は常に chain で揃えている**ため、SYNC を変えても二重音（リバーブ的な重影）は発生しない。SYNC が変えるのは「DAW に補正させる量」だけ
- 音が遅れて聞こえる場合は **SYNC を増やす**（DAW がより多く補正する＝このトラックの出力が前に出る）。逆に早い場合は負値
- VST2 は `SetLatency()` 経由で `audioMasterIOChanged` を送るため即時反映される。**VST3 はホストがアクティベーション時にしか `getLatencySamples()` を読み直さない**ため、SYNC 変更後に ENGINE を一度 OFF/ON（またはプラグインの bypass 切替 / 再生停止→再生）すること
- UI 表示例: `reported 210 ms = chain 190 ms + offset +20 ms | block 130 ms | queue in 4120 / out 6720 | LIVE MODE`

### 11.4 このラウンドの変更ファイル

| ファイル | 内容 |
|---|---|
| `src/RenderPacing.hpp` | 新規（オフライン判定。単体テスト可能） |
| `src/WorkerClient.hpp/.cpp` | `pushInputWait` の pending 制限、`pendingInputFrames()/pendingOutputFrames()`、見張り閾値の改善 |
| `src/RVCRealtime.h` | `kSyncOffset`、`kCtrlLatencyInfo`、`mPacing`、`mReportedLatencyFrames`、`mRenderStalls` |
| `src/RVCRealtime.cpp` | SYNC スライダー追加、`ApplyLatency()` の offset/tail 計算、阻塞時間の実測と判定への受け渡し、RENDER 診断表示 |
| `tools/latency_check.cpp` | `checkRenderPacing()` を追加（実時間→誤検知しない／書き出し→検出してラッチ／再生復帰→解除） |
| `tools/vst2_smoke.cpp` | パラメータ数が 13 になったことへの追従 |
| `CMakeLists.txt` | `src/RenderPacing.hpp` をソースリストに追加 |
| `README.md`, `README.en.md`, `resources/README.txt` | SYNC の使い方（調整手順）と RENDER MODE 表示の説明を追記 |


### 11.5 残存遅延の測定と SYNC の決め方

DAW 側の補正後も遅れが残る場合の要因は主に次の 4 つで、SYNC でまとめて吸収できる。

| 要因 | 目安 |
|---|---|
| DAW のプラグイン遅延補正がモニタリング経路に適用されない／ASIO バッファ分が追加される | ASIO 入出力バッファの合計（例 128 samples @48k = 2.7 ms、512 = 10.7 ms） |
| 実際のチェーン遅延がモデルより大きい（CUDA graph 再キャプチャ、GPU 混雑、入力リングの滞留） | 数 ms 〜 数ブロック |
| ホストが VST3 の `getLatencySamples()` を再生中に読み直さない（設定変更後） | 設定値全体（ENGINE 入れ直しで解消） |
| ソフトウェアモニタリングとダイレクトモニタリングの混在 | 補正不能（モニタリング経路を確認） |

**手順（推奨）**

1.  clic 音やアタックが明瞭なテイクを録音し、插件を挿していない参考トラックと並べて波形を拡大する
2.  插件トラックの遅れ量 `Δ`（サンプル）を読む
3.  `SYNC ≈ Δ[ms]` に設定し、ENGINE を一度 OFF/ON して `reported` の値が変わったことを UI で確認する
4.  再生して重なりが 0 になることを確認。ずれていれば 2〜3 を 5〜10 ms 刻みで繰り返す
5.  `queue in` が大きい／`drop` が増えている場合は、SYNC より先に **Block を上げるか Context を下げる**（パイプラインが追いついていない証拠）

### 11.6 この環境で実施した検証（第 2 ラウンド）

- MSVC（VS 18 Insiders）で `src/RVCRealtime.cpp` を **VST2 / VST3 の両構成**でコンパイル → エラーなし
- `src/WorkerClient.cpp`（/W4）→ 新規警告なし
- `rvc-latency-check.exe` → `latency accounting OK`（遅延算術）と `render pacing detection OK`（実時間では誤検知、書き出しでは検出してラッチ、再生復帰で解除）
- `rvc-worker-smoke.exe` / `rvc-vst2-smoke.exe` → ビルド成功（VST2 側の期待パラメータ数は 13、期待 `initialDelay` は 9120）
- `python -m py_compile worker/rvc_worker.py` → 成功

**要ユーザー確認**: `scripts/build.ps1` での DLL 実ビルドと DAW 上での体感調整（SYNC の値は環境固有）。書き出し時に UI が `RENDER MODE` を表示し、`dry fallback xN` が 0 であること、`queue in` がプレフィル程度に収まっていることを確認すること。`dry fallback` が増える場合は worker が追いついていないため Block を上げる／Context を下げる。


---

## 12. 第 3 ラウンド：書き出し冒頭 3〜5 秒が dry になる問題の修正

### 12.1 症状

オフラインレンダリングで **冒頭 3〜5 秒分が dry（変換前）で書き出し、その後は wet** になる。

### 12.2 原因

書き出しではホストが壁時計より速く process を呼び続ける。11 章で導入した判定は
「**ホスト側の wall clock 進行 100 ms** を観測してから RENDER 判定」だったが、書き出し速度が
例えば 30〜50 倍だと **100 ms の壁時計 = 3〜5 秒分の音声**に相当する。この観測待ちの間に

1. 判定が LIVE のまま → 非ブロッキング経路
2. そのうえモデルロード中（数秒）で `isReady() == false` → **`passthrough()` で dry を出力**

dry で書き出された頭部分是々できないため、そのまま結果に残っていた。

### 12.3 修正

`src/RenderPacing.hpp` に **即時性の高い判定規則**を追加した。

| 規則 | 内容 |
|---|---|
| fast gap | process 間の**ホスト側時間**（プラグイン自身の待機を除外）が 1 ms 未満の状態が 2 回連続で続く → 即 RENDER ラッチ。書き出しでは 2〜3 callback（≈1〜2 ms の壁時計）で確定する |
| ratio（従来） | 短窓（25 ms）でのサンプル進行 / 壁時計比が 1.5 超 → RENDER。1.3 未満 → LIVE |
| release | ホスト側ギャップが期待間隔（nFrames / sr）の 0.75 倍以上が 3 回連続 → LIVE 復帰（実時間再生に戻る） |
| 初回 callback | 計測基準がないため判定しない（`elapsedMs < 0` で無情報扱い） |

`renderSuspect()`（fast gap 1 回）を **RENDER ラッチ前のヒント**として `ProcessBlock` で使用し、
エンジン ON かつ worker 未準備の時点で既に **モデルロード完了まで待機**するようになった。
これにより dry になる可能性があるのは実質 1 callback（DAW のブロック長ぶん、例 512 @48k = 10.7 ms）だけ。

あわせて:

- **待機タイムアウトを拡張**: ホストがオフラインを明示した場合 ready 240 s / push・pop 120 s、推定判定でも ready 60 s / push・pop 20 s。推定判定の 5 s では、書き出し途中で worker が間に合わず dry パッチを作る余地があった
- **`WorkerClient::waitForStreamReset()`（新規）**: `OnReset()` が要求したパイプライン flush（リング clear + 正しい prefill 積み直し）が適用されるのを待ってから書き出し入力を与える。ライブセッション中にリングへ流し込まれた古い音声や位相のずれた内容が、書き出しの頭に混入するのを防ぐ
- **dry フォールバックの計上**: worker 待ちで準備できなかった場合も `mRenderStalls` を増やし、UI の `RENDER MODE (dry fallback xN)` に反映

### 12.4 変更ファイル

| ファイル | 変更 |
|---|---|
| `src/RenderPacing.hpp` | fast gap 規則・suspect・release・初回無情報扱い |
| `src/WorkerClient.hpp/.cpp` | `waitForStreamReset()` 追加 |
| `src/RVCRealtime.cpp` | `blockMode = hostOffline ∨ inferred ∨ suspect`、ready/push/pop タイムアウト拡張、flush 待機、stall 計上、`elapsedMs = -1` の初回扱い |
| `tools/latency_check.cpp` | `checkRenderPacing()` を 4 ケースに拡張（初回判定しない／実時間で誤検知しない／2 callback でラッチ／ブロッキング中に落ちない／実時間復帰で解除） |
| `ANALYSE.md`, `README.md`, `README.en.md`, `resources/README.txt` | 本書記 12 章と書き出しの注意（冒頭 `chain` 分は遅延補正が埋める）を追記 |

### 12.5 検証結果（この環境）

- `src/RVCRealtime.cpp` を VST2 / VST3 の両構成で MSVC コンパイル → エラーなし
- `rvc-latency-check.exe` → `latency accounting OK` + `render pacing detection OK`（全ケースパス）

### 12.6 書き出し時の仕様上の注意（残る仕様どおりの挙動）

- 書き出し出力は `chain`（既定 190 ms）遅延する。**先頭 `chain` フレームは wet 側のプレフィル（無音）**で、
  その後から変換音が始まる。DAW の遅延補正が有効であればホストがこの分をプリロール（先読み）で吸収し、
  位相は元通りになる。補正を切った書き出しでは、結果クリップ全体が `chain` 分後ろにずれて見える
  （変換自体は冒頭からかかっている）。その場合は **書き出し時の遅延補正を ON** にするか、
  生成クリップを −`chain` ms（UI に表示される chain 値）シフトしてほしい
- 末尾も同じ長さだけパイプライン内に音が残るため、`getTailSamples()`（=`reported + 2×block`）を報告済み。
  tail を尊重しないホストでは末尾が切れるので、書き出し範囲を少し延ばすこと


---

## 13. UI 要求（第 4 ラウンド）: 右クリック / ダブルクリックでリセット、フォルダからのモデル選択

### 13.1 要求

1. 画面の項目を**右クリックでメニュー**を表示し、デフォルト値にリセットできること
2. 項目の**ダブルクリック**でもデフォルト値にリセットできること
3. MODEL / INDEX について、**フォルダを選択するボタン**を追加し、そのフォルダ内の `*.pth` / `*.index` を
   自動認識して選択できるようにする（既存のファイル選択項目はそのまま残す）

### 13.2 実装方針（iPlug2 の正規経路を使用）

| 機能 | 使った API | 根拠 |
|---|---|---|
| 右クリックメニュー | `IControl::CreateContextMenu(IPopupMenu&)` + `IControl::OnContextSelection(int)` | `IGraphics.cpp:1052-1058` がパラメータ紐付けコントロールの右クリックを `PopupHostContextMenuForParam()` に流す。VST3 では `IControl` が `Steinberg::Vst::IContextMenuTarget` を実装し `executeMenuItem(tag) → OnContextSelection(tag)`（`IControl.h:521`）。VST2 などでは `DoCreatePopupMenu(..., isContext=true)` 経由で同じコールバックに到達する |
| 既定値リセット | `IControl::SetValueToDefault()` | パラメータの既定値へ戻し、宿主へ値を送る（`IControl.cpp:183-196`） |
| 値の直接入力 | `IControl::PromptUserInput()` | テキスト編集ボックス（または列挙値のポップアップ）を開く |
| ダブルクリック | `OnMouseDblClick` → `SetValueToDefault()` | iPlug2 の既定動作と同じ。本プラグインでは以前、値ボックスのダブルクリックがテキスト入力を開いていたため、明示的にリセットへ戻した |

`IGraphics::CreatePopupMenu()` は選択すると**パラメータ値そのものを書き換える**ため右クリック用途には不適。
`CreateContextMenu` 系は値を変えずにメニューだけ出せるのでこちらを使った（VST3 宿主が自項目を同じメニューに追加できるという利点もある）。

メニュー項目は全パラメータ共通のヘルパー `BuildParamContextMenu()` で生成:

- `Reset to default: <IParam::GetDisplay(default)＋単位>`（例 `130 ms`, `RMVPE`, `on`）
- `Enter value...`

対象コントロールは `RVCSliderControl`（スライダー全 12 項目）、`RVCToggleControl`（ENGINE）、
`RVCMenuButtonControl`（F0 METHOD）に拡張した。

### 13.3 DIR ボタン（フォルダスキャン）

`MODEL` / `INDEX` 行の既存「...」ボタンの左に **DIR** ボタン（`RVCFolderScanControl`）を追加。

1. 左クリック → `IGraphics::PromptForDirectory()` でフォルダ選択 → 配下をスキャン → 一覧をポップアップ
2. 1 件だけなら即適用、複数ならメニューから選択
3. **右クリック** → 前回選んだフォルダを再スキャン（ダイアログなし）

- MODEL 行: `*.pth` を一覧化。選択すると**同一フォルダ・同一 base name の `*.index` を自動ペアリング**（RVC の慣習）
- INDEX 行: `*.index` を一覧化。`(none)` を含み、選ぶと索引を解除
- ステータス行に `MODEL scan: N file(s) found` / `Model selected: xxx.pth (matching index paired)` を表示
  （1 行表示なので `ClampLine()` で 92 文字に丸める）
- **キャンセル安全**: フォルダダイアログを閉じただけ（選択なし）の場合は `ChooseDirectoryAndScan()` が `false` を返し、
  現在のモデル／索引は一切変更しない。INDEX 行で該当ファイルが無い場合は `(none)` 1 件だけのメニューになり、
  解除は明示的な選択操作が必要（誤って索引が消えることはない）
- 適用は既存の `SetModelPath()` / `SetIndexPath()` 経由（worker 停止 → 設定保存 → ラベル更新）
- 選択フォルダは `settings.ini` の `ModelDir` / `IndexDir` に保存し、次回初期値にする
  （`SetRvcRoot()` は従来どおり両者を root にリセット）

スキャン処理はテスト可能にするため新 header **`src/FileScan.hpp`**（`namespace rvc`）へ分離:

- `ScanDirectoryForExtension(dir, L"pth")` — `FindFirstFileW` ベース、**サブフォルダ・隠し・reparse を除外**、
  拡張子は大小無視で比較、名前でソート、`kMaxScannedFiles = 200` で上限、末尾区切り文字は許容、
  存在しないフォルダは空配列（エラーなし）
- `FileNameOf()` / `StripExtension()` / `Utf8ToWide()` / `WideToUtf8()`（Win32 側は UTF-16、内部は UTF-8）

### 13.4 変更ファイル

| ファイル | 変更 |
|---|---|
| `src/FileScan.hpp`（新規） | フォルダスキャンとパス系ヘルパー（header only） |
| `src/RVCRealtime.h` | `ChooseDirectoryAndScan()` / `ApplyChosenFile()` / `SetStatusNote()`、`mStatusNote`、`mModelFiles` / `mIndexFiles` |
| `src/RVCRealtime.cpp` | `BuildParamContextMenu()` / `HandleParamContextSelection()`、`RVCToggleControl` / `RVCMenuButtonControl` / `RVCFolderScanControl`、`attachFileRow()` の DIR ボタン、`ClampLine()`、ModelDir/IndexDir の読み書き。重複していた `FileNameOf` / `StripExtension` / `ScanDirectoryForExtension` は header へ移動 |
| `CMakeLists.txt` | plugin / `rvc-latency-check` のソースに `src/FileScan.hpp` を追加 |
| `tools/latency_check.cpp` | `checkFileScan()` を追加（`voice.PTH` の大小混在、サブフォルダ除外、並び順、`(none)` 判定に使う base name 一致、末尾区切り、存在しないフォルダ） |
| `README.md` / `README.en.md` / `resources/README.txt` | ダブルクリック＝リセット（従来の「ダブルクリックで数値入力」記述を修正）、右クリックメニュー、DIR ボタンの手順 |

### 13.5 検証結果（この環境）

- `src/RVCRealtime.cpp` を **VST2 / VST3 の両構成**で MSVC `/W4 /permissive- /utf-8` → **本プロジェクトソースの警告ゼロ**、エラーなし
- `rvc-latency-check.exe` → `latency accounting OK` / `render pacing detection OK` / **`model/index folder scan OK`**
- `tools/worker_smoke.cpp`、`tools/vst2_smoke.cpp` も `/W4` でコンパイル OK（UI 変更の影響なし）

### 13.6 未検証・注意

- ポップアップの**実表示は GUI 起動が必要なためこの環境では未確認**。挙動は iPlug2 の右クリック／コンテキストメニュー契約に基づく
- VST3 宿主では宿主自身の項目（宿主側の Reset / Automation など）が同じメニューに混在する。項目番号は本プラグイン独自 tag で管理されるためリセットの動作は壊れない
- 自動ペアリングは「同一フォルダ・同一 base name」のみ（RVC の standard 配置に一致）。別名の索引は INDEX 行で選ぶ
- 200 件を超えるフォルダは名前順の先頭 200 件のみ表示


---

## 14. 第 5 ラウンド：ボタン 1 個化・ファイルダイアログ経由のフォルダ指定・押下で白くなる・スライダー数値の重なり

### 14.1 要求と原因

| 要求 | 原因 / 結論 | 根拠 |
|---|---|---|
| フォルダ指定は既存「...」と同じ**ファイル選択ダイアログ**を使う | 前ラウンドは `IGraphics::PromptForDirectory()`（Windows ではツリー型のフォルダピッカー）を使っていた。`IGraphicsWin::PromptForFile()` は `GetOpenFileNameW` + `OFN_PATHMUSTEXIST` のみで、**Open ダイアログはフォルダ自体を戻り値にできない**（フォルダを選ぶとその中へ移動するだけ）。そこで「**フォルダ内の任意の `*.pth` を選ぶ → その親フォルダをモデルDIRとみなす**」方式に変更。コールバックの 2 引数目が選択ファイルのディレクトリ | `IGraphicsWin.cpp`（`OPENFILENAMEW ofn; ofn.Flags = OFN_PATHMUSTEXIST;`） |
| ボタンは**1 つ**、押すとフォルダを選び、中の `.pth` / `.index` を MODEL / INDEX にセット（**それぞれ最初に見つかった 1 件**） | MODEL 行の **DIR** ボタン 1 個のみに統合。INDEX 行のボタン、各行の個別ファイル選択（`ChooseModel` / `ChooseIndex`）、前ラウンドの一覧選択（`RVCFolderScanControl`）は削除。適用は名前順ソートの 1 件目 | `src/FileScan.hpp` |
| **ボタンを押すと真っ白**になることがある | ① `IVButtonControl::DrawWidget()` は `bool pressed = (bool)GetValue();` で押下状態を描画 ② 押下時の塗り色は `GetColor(kPR)` で、本テーマは `.WithColor(kPR, kText)` = RGB(233,232,226) ≒ **白** ③ `IButtonControlBase::OnMouseDown()` が `SetValue(1.)` するが、0 に戻すのは `OnEndAnimation()` のみ。既定の `SplashClickActionFunc` は `SetAnimation(SplashAnimationFunc, …)` を張るので戻るが、**ファイルダイアログを開くカスタム action はアニメーションを張らない** → value が 1 のまま＝押下色で塗り続く | `IControls.cpp`（`IVButtonControl::DrawWidget`）、`IControl.cpp:720-730`（`OnMouseDown`/`OnEndAnimation`）、`IControl.h:953-1010`（`DrawPressableRectangle/Ellipse` の pressed 塗り = `kPR`）、`IControl.cpp:45-47`（既定 action のみ animation を張る） |
| 各スライダーの現在値を**下**に表示し、重ならないように | `IVectorBase::MakeRects()` は `mStyle.valueText.mVAlign` で value 領域を決める。既定の `EVAlign::Middle` では `mValueBounds = clickableArea.GetMidVPadded(h/2)` かつ `mWidgetBounds = clickableArea.GetScaledAboutCentre(widgetFrac)` → **value が track の真ん中に重なる**。`EVAlign::Bottom` にすると value は下端の帯、widget はそこから減じた領域になり重ならない | `IControl.h:1213-1240` |

### 14.2 適用した修正

1. **`RVCActionButtonControl`**（新規, `IVButtonControl` 派生）
   `OnMouseDown()` で基底を呼んだ後 `SetValue(0.0); SetDirty(false);` を実行し、押下状態を即解除する。
   モーダルなファイルダイアログを開く全ボタン（RVC ROOT / PYTHON の「...」、MODEL の DIR）に使用。
   → 白塗り残り（value=1 の固定）を解消。
2. **`RVCModelFolderControl`**（新規, 上記派生）
   左クリック = ファイルダイアログ（`"pth"` フィルタ）→ 選んだファイルの親フォルダを `ApplyModelDirectory()` へ。
   右クリック = 前回フォルダを再適用（ダイアログなし）。`mRightClick` で判別。
3. **`ApplyModelDirectory()`**
   - 直下をスキャン → `*.pth` 1 件目 / `*.index` 1 件目を `SetModelPath()` / `SetIndexPath()` に反映
   - 直下に index が無い時だけ `ScanDirectoryTreeForExtension()`（サブフォルダ **深さ 3 まで**）にフォールバック
     （RVC 標準の `assets/weights` + `assets/index/<name>` 配置対策）
   - `*.pth` が 1 件も無ければ现状を維持し、状態行に `No *.pth model found in <folder>`
   - 適用後は `folder has N model(s) / M index(es): a.pth + a.index` を表示（1 行なので `ClampLine()` で 92 字）
   - `ModelDir` / `IndexDir` を settings.ini へ保存し、次回のダイアログ初期位置に使用
4. **`FileScan.hpp` 拡張**: `ListSubDirectories()` と `ScanDirectoryTreeForExtension()`（`kMaxScanDepth = 3`、
   隠し/リparse 跳过、200 件上限、フルパスでソート）
5. **レイアウト**
   - `MakeStyle()`: `.WithValueText(IText(13.f, kText, "Roboto-Regular", EAlign::Center, EVAlign::Bottom))`、
     `WithWidgetFrac(0.55f → 0.75f)`
   - 3x3 グリッド: cellHeight 62→**74**、gapY 10→**8**（3 行目の下端 538）
   - 最下行: bottomY 566→**548**、bottomHeight 44→**58**（OUTPUT / SYNC の value 帯を確保）
   - 結果: label（上）/ track（中）/ value（下）が重ならない。UI 高さ 630 内に収まる
6. 削除: `PathRow` enum、`ChooseModel()`、`ChooseIndex()`、`ChooseDirectoryAndScan()`、`ApplyChosenFile()`、
   `RVCFolderScanControl`（`RVCRealtime.h` の宣言も整理）

### 14.3 検証結果（この環境）

- `src/RVCRealtime.cpp` を **VST2 / VST3 の両構成**で MSVC `/W4 /permissive- /utf-8` → exit 0、自社ソースの警告ゼロ
- `rvc-latency-check.exe` → `latency accounting OK` / `render pacing detection OK` / `model/index folder scan OK`
  - folder scan に再帰スキャンの回帰テストを追加（直下のみ / サブフォルダの index / 順序 / 隐藏・サブ除外）

### 14.4 既知の制限

- Open ダイアログではフォルダ単体を選べないため、**モデルフォルダ指定は「中の .pth を 1 つ選ぶ」操作**になる
- 同じフォルダに複数モデルがあると**名前順の 1 件目**だけが使われる（個別選択は要求どおり廃止）
- 索引は「直下 → 無ければサブフォルダ 3 層まで」。全く別のツリーの索引は指定できない
- GUI 実表示はこの環境で確認できない（白塗り解消・value 位置は iPlug2 の描画コード解析に基づく）



---

## 15. 第 7 ラウンド：READY で再生すると冒頭 3〜5 秒が変換されない／dry fallback が頻発

### 15.1 症状と原因（いずれも第 6 ラウンドの Formant 対策が引き起こしていた）

| # | 症状 | 原因 |
|---|---|---|
| 1 | READY の状態で再生すると最初の 3〜5 秒が dry（未変換）で鳴り、その後に wet が入る | 再生開始時にホストが `OnReset()` を呼び、そこから `SyncParametersToWorker()` が全パラメータを**再生**する。`OnParamChange(kF0Method)` は常に `restartExpected = true` のため、ここで wet フェード（`kWetFadeMs = 3000 ms`）が毎再生時に装填されていた。実際に chain は再起動しないので `reprimeEpoch` は動かず、`targetBlend = 0` が 3 s 続き、blend の上り（2048 フレーム）と prefill 待ちが加算されて 3〜5 s になる（ENGINE を入れた直後も同じ） |
| 2a | 書き出し・再生を問わず `dry fallback xN` が増える | worker の `prewarm()` が formant / F0 method 初適用で `restart_chain()` を 2 回実行するが、bridge は `workerReprimeSeen_ = 0` で起動するため**最初の実ブロックで偽の chain 再起動**を判定 → `flushStream()` がリングを捨てて prefill を積み直す（＝先頭ぶんが飛ぶ） |
| 2b | 同上 | 入力バックログ見張りの閾値が `prefill + block/2` で、正常運用（worker ブロックぶん＋ホストブロックぶんの残り）でも発動し得た。発動のたびに flush → wet の穴 |
| 2c | 同上 | `popOutputWait()` は `isReady()` が一瞬 false になる flush の窓で 0 サンプルを返して打ち切っていた。flush 1 回 = dry パッチ 1 回として計上されていた |
| 2d | 再生中に `RENDER MODE` 表示＋dry 増加 | fast gap 判定が絶対値 1 ms・2 回連続で、device buffer 再同期などの瞬間バーストでラッチ。しかもプラグイン自身の待機を wall clock から差し引くため、live で blocking 待機に入ると hostMs≈0 となりラッチが解けない（枯れ→待機→ラッチ継続の悪循環） |
| 2e | 一瞬枯れると wet の回復が遅い | pop が枯れるたびに `mWetFramesSeen = 0` としていたため、回復に prefill ぶん（既定 140 ms〜）の wet 消失が加算される |

### 15.2 修正内容

| ファイル | 変更 |
|---|---|
| `src/RVCRealtime.cpp` | フェード装填は「ユーザーが実際に動かした && エンジン ON && worker READY」のときだけ（`mSyncingParameters` の再生を除外）。`OnReset()` で `mWetFadeFrames` と epoch を確実にクリア。pop が枯れても `mWetFramesSeen` を戻さない（epoch が動いた時だけ再プライミング）。dry fallback の計上は `mRenderMode` かつ `wetRead != nFrames` のときだけ。`DetectOfflineRender(nFrames, hostOffline)` は render が確立するまで自前待機を差し引かない。パイプライン flush 待機は render のときだけ（live では待たない）。render（推定を含む）ではモデルロードを待つ（推定は 60 s 上限）。推定 render の push/pop を 20 s → 10 s。ホストブロック数を `ResizeBuffers()` 経由で bridge へ伝える |
| `src/RenderPacing.hpp` | fast gap を絶対値ではなくブロック周期の 25 %（上限 3 ms）で判定。suspect = 3 回連続、latch = 6 回連続。wall clock 周期に戻れば 2 回で解除し、あわせて streak と窓をクリア。ratio 規則は「1.5 倍」に加えて窓内の超過が 8 ブロック以上であることを要求（device resync のバーストでラッチしなくなる） |
| `src/WorkerClient.hpp/.cpp` | `setHostBlockFrames()` を追加し（`ResizeBuffers()` と live の `ProcessBlock()` が報告）、見張り閾値を `inputBacklogLimitFrames() = prefill + max(block/2, max(hostBlock, 4096))` に拡大（単体テスト可能）。`popOutputWait()` は flush 窓を 300 ms スライスで待ち、エンジン off のときだけ諦める。READY 遷移時に worker の chain カウンタを吸収し、新規 launch 後にだけ 1 回明示的に再プライミングを通知 |
| `worker/rvc_worker.py` | `prewarm()` 末尾で `reprime_epoch = 0`（warmup の再起動は状態をクリア済みなので bridge が知る必要がない）。READY 報告時に `REPRIME_OFFSET` を公開 |
| `tools/latency_check.cpp` | `checkRenderPacing()` を 5 ケースに拡張（実時間のバーストはラッチしない／解除する／書き出しは数 callback でラッチ）。`checkBacklogWatchdog()` を追加 |

### 15.3 検証結果（この環境）

- `cmake --build build --config Release --target RVCRealtime-vst2 RVCRealtime-vst3 rvc-latency-check rvc-worker-smoke rvc-vst2-smoke` → エラーなし（従来からの C4324 のみ）
- `build\Release\rvc-latency-check.exe` → `latency accounting OK` / `render pacing detection OK` / **`input backlog watchdog OK`** / `model/index folder scan OK`
- `build\Release\rvc-vst2-smoke.exe build\out\RVCRealtime.dll` → `VST2 OK inputs=2 outputs=2 params=13 dry_max_error=0 latency=0`
- `python -m py_compile worker/rvc_worker.py` / `scripts/test-params.py` / `scripts/test-gate.py` → OK

### 15.4 実機での確認事項

1. READY にしてから再生 → **頭から変換音**が出る（先頭 `chain` ぶん＝既定 190 ms は DAW の遅延補正がプリロールで吸収）。UI は `LIVE MODE` を示し `dry fallback` は表示されない
2. 書き出し → `RENDER MODE`（ホストがオフラインを明示しない環境では推定）、`dry fallback x0`、`queue in` は prefill 程度
3. Formant / Index / F0 METHOD を実際に動かしたときだけ wet が一瞬フェードアウトし、chain 再起動後に戻る（従来どおり）
4. GPU が Block に追いつかない場合（`inference slower than block`）は従来どおり **Block を上げるか Context を下げる**。見張り発動は抑制されたが、追いつかないこと自体は解消しない

