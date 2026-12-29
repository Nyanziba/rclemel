# `take` や `tick` で待ってから起きるまで

元のコード：`src/rcl.emel` の `Subscription.take`、`Timer.tick`、`Service.receive`、`Client.call`、`Rcl.wait`、`src/rcl_shim.c` の `park_on`、`claim_and_complete`

ノードのコードが `chatter.take()` や `tick.tick()` を呼ぶと、来ている物があればすぐに戻り、無ければその場で待つ。ここでは `Rcl(executor:)` の上で、待っているタスクを誰が起こし、どう戻るかを追う。

`take`、`tick`、`receive`、`call` の待ちは、どれも同じ形をしている。

1. **取ってみる**（Emela）：あれば、それを返して終わり。
2. **待つ**（C）：無ければ、いまのタスクを、C の側にある欄に入れて止まる。
3. **起こされる**（C）：別の誰かが、欄からタスクを取り出して起こす。
4. 1 に戻って、もう一度取ってみる。

起こす側は「何か来たかもしれない」と知らせるだけで、中身は渡さない。中身は、起きたタスクが取りに行く。だから、起きても何も無いことがあり、そのときはまた待つ。

API の使い方は [usage.md](design/usage.md)、この形にした理由は [rationale.md](design/rationale.md)、スレッドとロックの決まりの全部は [rcl_shim.h](../src/rcl_shim.h) の先頭のコメントにある（どれも英語）。

## メッセージが 1 つ届いて `take` が戻るまで

<details><summary>元のコード</summary>

- `src/rcl.emel`：`Subscription.take`、`Rcl.take`、`taken`、`Rcl.wait`、`check`
- `src/rcl_shim.c`：`park_on`、`attach_readiness`、`on_rmw_event`、`notify_ready`、`rclem_notify`、`claim_and_complete`、`RCL_RET_SUBSCRIPTION_TAKE_FAILED`（rclem_slot_take の、空だったときの分かれ道）
- `src/rcl_shim.h`：`rclem_waiter`、`wake`（rclem_slot の中の欄）

</details>

欄（`wake`）は、エンティティごとに 1 つある。中には、待っているタスクと、「何か来た」という印（`pending`）が入る。`Client` だけは欄の持ち方が違う（[待ちの終わり方](#待ちの終わり方)）。

図は、`Events` で、まだ何も届いていないときに `take` を呼んだ場合。

```mermaid
sequenceDiagram
  participant T as ノードの<br>タスク
  participant W as C の欄<br>（wake）
  participant D as DDS の<br>スレッド

  Note over T: 取ってみる → 空
  T->>W: 自分を入れて止まる
  Note over T: 止まっている間、<br>ほかのタスクが動く
  Note over D: メッセージが届く
  D->>W: 印を付け、<br>タスクを取り出す
  D-->>T: 起こす（OK）
  Note over T: もう一度取る<br>→ メッセージ。<br>take が戻る
```

起こされたタスクがすぐに動くとは限らない。Emela のコードは 1 本のスレッドで動くので、いま動いているタスクが待ちに入ってから、続きが動く。

### 欄に入れる順番

<details><summary>元のコード</summary>

- `src/rcl_shim.c`：`park_on`、`claim_and_complete`、`rclem_notify`、`shutdown_slot`、`keepalive_cb`、`cancel_cb`、`arm_timer`、`arm_wait_set`、`before`（rclem_slot_park の、待つ物ごとの準備を選ぶ所）
- `src/rcl_shim.h`：`RCLEM_KEEPALIVE_MS`

</details>

「取ってみたら空だった」と「欄に入れた」の間に届くことがある。取りこぼさないように、`park_on` は次の順に進む。

1. もう閉じていれば、入れずに `SHUTDOWN` で戻す。
2. 印が付いていれば、印を消し、入れずに `OK` で戻す。
3. 外のスレッドに見せる前の準備をする。もう割り込まれていれば、ここで `CANCELLED` で戻す。
   - 割り込み（`Task.timeout` など）を受ける登録。
   - とても長いタイマーの登録。外のスレッドを待つ間に、Emela のランタイムが「待つ物が無い」と見て終わらないためのもの。
   - `Events` の `tick` なら、次の期限に鳴る timerfd の登録。
4. 欄が空なら入れる。ほかのタスクが入っていれば、defect（プログラムの誤りを表す失敗）になる。`Client` の待ちは、そうならない。
5. `WaitSet` なら、`rcl_wait` で待つ物に加えて、待っているスレッドに知らせる。
6. もう一度、印と「閉じたか」を見る。変わっていれば、自分で欄から取り出して戻す。

起こす側は、印を付けてから欄を見る。だから、欄に入れる前に届けば 2 か 6 で気づき、入れたあとに届けば起こす側が見つける。両方が同時に気づいても、欄から取り出せるのは片方だけで、取り出せたほうだけが起こす。

## 起きたあとの取り方

<details><summary>元のコード</summary>

- `src/rcl.emel`：`Subscription.take`、`Rcl.take`
- `src/rcl_shim.c`：`rclem_notify`、`pending`（park_on の、印が付いていたときの分かれ道）、`capped`（rclem_slot_take の、取らずに空と答える行）、`burst`（同じく、取れた数を数える行）、`RCL_RET_SUBSCRIPTION_TAKE_FAILED`（同じく、空だったときの分かれ道）、`burst_spent`、`yield`（rclem_slot_park の、譲るときの分かれ道）、`yield_cb`
- `src/rcl_shim.h`：`RCLEM_BURST`

</details>

**1 回は空振りする。** 起こす側が付けた印は、タスクが起きたあとも残る。だから `take` は、届いた物を全部取ったあとの最初の待ちでは止まらずに戻り、もう 1 回空を見てから本当に止まる。1 つずつ届くトピックでは、1 つにつき rcl の take を 3 回呼び、2 回は空になる（`Events` で 64 バイトを送り返す[計測](design/perf.md#end-to-end)でも、同じ回数だった）。

**32 回続けて取ると、1 回譲る。** 届くのが速くて空にならないとき、`take` はいつまでも止まらない。そこで、空を見ないまま 32 回取ると、次の 1 回は取らずに「空」と答える。続く待ちは、準備のできているタイマーやほかのタスクを先に動かしてから戻る。ここに書いたのは `take` の話で、`receive` の決まりは [rcl_shim.h](../src/rcl_shim.h) の「yield」にある。

## 誰が起こすか

<details><summary>元のコード</summary>

- `src/rcl_shim.c`：`attach_readiness`、`on_rmw_event`、`notify_ready`、`RCLEM_BY_TIMERFD`（rclem_timer_open の、起こし方を選ぶ所）、`before`（rclem_slot_park の、待つ物ごとの準備を選ぶ所）、`arm_timer`、`timer_fd_arm`、`timer_ready_cb`、`rclem_slot_timer_cancel`、`rclem_slot_timer_reset`、`arm_wait_set`、`watched`（wait_main の、rcl_wait に入れる物を選ぶ行）、`timers`（wait_main の、準備のできた物を起こす所）、`rclem_slot_trigger`、`server_poll_cb`、`arm_server_poll`、`rclem_slot_park_server`
- `src/rcl_shim.h`：`RCLEM_SERVER_POLL_MS`

</details>

| 待っているもの | `Events` | `WaitSet` |
|---|---|---|
| `take`、`receive`、`call`、QoS イベントの `next` | DDS のスレッド | `rcl_wait` を回すスレッド |
| `tick` | Emela のランタイム（timerfd） | `rcl_wait` を回すスレッド |
| `GuardCondition` の `wait` | `trigger()` を呼んだタスク | 同じ |
| `wait_for_service` | Emela のランタイム（50 ミリ秒ごとに見る） | 同じ |

どちらを選ぶかは [usage.md](design/usage.md#switching-executors) にある。待ちの動きで違うのは、次の所。

- **`Events` のタイマー**：待つたびに、timerfd を次の期限に合わせる。待っている間に `reset()` を呼ぶと、新しい期限に合わせ直す。`cancel()` を呼ぶと、timerfd も止まる。どちらも、呼んだだけではタスクは起きない。
- **`WaitSet` が見ている物**：タスクが待ち始めた物を `rcl_wait` に入れ、準備ができて起こすと外す。次に待つときに、また入れる。QoS イベントだけは扱いが違う（[rcl_shim.h](../src/rcl_shim.h) の「qos event」）。誰も待っていない間に届いたメッセージは、次の `take` が取る。
- **同時に準備ができたとき**：`WaitSet` は、タイマーを先に起こす。`Events` には、この決まりは無い。
- **`Events` でも `rcl_wait` を使うとき**：DDS のスレッドから知らせる仕組みを rmw が持たないエンティティだけは、`WaitSet` と同じスレッドが起こす。

## 待ちの終わり方

<details><summary>元のコード</summary>

- `src/rcl.emel`：`Subscription.take`、`Timer.tick`、`Service.receive`、`Client.call`、`Rcl.wait`、`check`、`raise`
- `src/rcl_shim.c`：`park_on`、`cancel_cb`、`shutdown_slot`、`RCLEM_SHUTDOWN`（rclem_slot_park の、もう閉じられていたときの分かれ道）、`closed`（close_slot の、待ちを終わらせる所）、`ws_record_failure`、`ws_fail_members`、`ws_failed`（rclem_slot_park の、スレッドが止まっていたときの分かれ道）、`waiter`（同じく、call が呼び出しごとの欄で待つ所）、`sweep_calls`、`rclem_slot_park_server`、`park_polling`、`server_extra_cb`
- `src/rcl_shim.h`：`RCLEM_SERVER_POLL_MS`

</details>

`take`、`tick`、`receive`、`call` の待ちは、次のどれかで終わる。

| C が返すもの | いつ | Emela の側 |
|---|---|---|
| `OK` | 何か来たかもしれない | もう一度取ってみる |
| `SHUTDOWN` | Shutdown になったか、エンティティが閉じられた | `Shutdown` で失敗する |
| `ERROR` | 起こす役の `rcl_wait` のスレッドが、rcl の失敗で止まっている | `RclError` で失敗する |
| `CANCELLED` | `Task.timeout` などに割り込まれた | 続きは動かない。届いているメッセージは残り、次の `take` が受け取る。`call` の応答は捨てられる |
| defect | 同じエンティティを、ほかのタスクがもう待っている | 受ける所が無ければ、プログラムごと終わる（終了コード 101） |

`Client` だけは、いくつものタスクが同時に待てる。`call` は呼び出しごとに欄を持ち、`wait_for_service` は、2 つ目からのタスクも、それぞれ 50 ミリ秒ごとに見る。

## Shutdown のとき

<details><summary>元のコード</summary>

- `src/rcl.emel`：`Rcl.wait`、`Rcl.publish`、`check`、`raise`、`taken`、`each`、`every`、`serve`、`Rcl.shutdown`、`Rcl.wait_for_shutdown`
- `src/rcl_shim.c`：`sigaction`（signals_attach の、受けるシグナルを決める 2 行）、`on_signal`、`signal_relay`、`request_shutdown`、`shutdown_slot`、`claim_and_complete`、`live_slot`、`RCLEM_SUBSCRIPTION`（rclem_slot_take の、閉じたかを見る所）、`RCLEM_PUBLISHER`（rclem_slot_publish の、閉じたかを見る所）、`rclem_context_shutdown`、`rclem_context_park`

</details>

Ctrl-C（SIGINT）か SIGTERM を受けた場合。

```mermaid
sequenceDiagram
  participant W as C の欄<br>（全部）
  participant R as 中継の<br>スレッド
  participant T as 待っていた<br>タスク

  Note over R: シグナルの受け口が<br>パイプで知らせる
  R->>W: 閉じた印を付け、<br>タスクを取り出す
  R-->>T: 起こす（SHUTDOWN）
  Note over T: take が Shutdown で<br>失敗する
  Note over T: each、every、serve は<br>ここで普通に終わる
  Note over T: with を内側から<br>順に閉じる
```

`ros.shutdown()` は、中継のスレッドを通らずに、同じことをその場でする。

タスクは止められるのではなく、失敗を受け取って自分で終わる。だから、そのときどこにいたかで終わり方が違う。

| そのときのタスク | どうなるか |
|---|---|
| エンティティを待っている | 起こされて、`Shutdown` で失敗する |
| 起こされたが、まだ動いていない | 取ろうとした所で `Shutdown`。届いていたメッセージは受け取れない |
| 計算している | そのまま続き、次に `take` や `publish` を呼んだ所で `Shutdown` |
| `Clock` の `sleep` で待っている | `Shutdown` では起こされない。眠り終わって、次に `take` や `publish` を呼んだ所で `Shutdown` |
| `ros.wait_for_shutdown()` で待っている | 失敗せずに戻る |

ただし、眠っているタスクも、割り込まれればそこで終わる。`Task.all` で並べたほかのタスクが `Shutdown` を受けずに失敗したときや、`Task.Group` の本体が終わったときに、割り込まれる。

シグナルを受けたあと、後始末が終わる前にもう一度送ると、後始末を待たずにプロセスが終わる。

## 自分でループを書くとき

元のコード：`src/rcl.emel` の `each`、`every`、`serve`、`TestRos.wait`、`TestRos.shutdown`、`src/rcl/sim.emel` の `POLL_MS`、`shut_down`、`is_shut_down`

`Rcl.each`、`Rcl.every`、`Rcl.serve` は `Shutdown` を受けて終わる。使わないなら、自分で受ける。受けないと `main` まで伝わり、`error: Shutdown` と出て、終了コード 1 で終わる。

次のテストは、`Shutdown` を受けて抜けることと、取る前に閉じると 2 通目を受け取れないことを確かめる。`test/` に置いて動かす。

```emela
import Rcl.{Node, Publisher, Ros, Shutdown, Subscribe, Subscription}
import Rcl.Qos
import StdMsgs.{StringMsg}
import Std.Clock.{Clock}
import Std.Console.{Console, TestConsole}
import Std.State.{State}
import Std.Task.{Task}

fn listen(chatter: use Subscribe[StringMsg]) {
  console <- Console
  loop next() {
    go_on = {
      console.print_line("受け取った: #{chatter.take().data}")
      True
    } escape {
      Shutdown -> False
    }
    if go_on { next() } else { console.print_line("Shutdown で抜けた") }
  }
}

@test
fn shutdown_ends_the_wait_and_drops_what_was_not_taken() {
  (_, lines) = State.run([], || {
    Rcl.simulate(|| {
      ros <- Ros
      clock <- Clock
      q = Qos.keep_last(10)
      with TestConsole, Node(name: "listener", namespace: "/") {
        with chatter = Subscription[StringMsg](topic: "chatter", qos: q) {
          with feed = Publisher[StringMsg](topic: "chatter", qos: q) {
            Task.both(|| listen(chatter), || {
              clock.sleep(10)
              feed.publish(StringMsg(data: "1 通目"))
              clock.sleep(10)
              feed.publish(StringMsg(data: "2 通目"))
              ros.shutdown()
            })
          }
        }
      }
    })
  })
  assert lines == ["受け取った: 1 通目", "Shutdown で抜けた"]
}
```

```sh
emela test --target js . shutdown_ends_the_wait
```

```text
test result: ok. 1 passed; 0 failed; 315 filtered out
```

emela 0.29.2 で動かした（当時のリポジトリの指定は 0.29.1）。`--target native` でも同じ。ROS 2 の上では動かしていない。

`TestRos` には、C の欄も DDS のスレッドも無い。待つときは、仮想の時計で少し眠っては見直す。だから、誰がどの順で起こすかは確かめられない。2 つのタスクが同じエンティティを待っても失敗しないので、defect になる誤りも見つからない。
