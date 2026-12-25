#pragma once
// プロセスの終了時（窓を閉じたとき）に、まだ「終わるのを待っていない」スレッドの入れ物（std::thread）が壊されると、
// C++ の規則で、強制終了（std::terminate → abort。Windows の記録では、例外コード 0xc0000409）になる。
// 相手を探している間・対戦中に窓を閉じると、アドレスの取得や接続のスレッドが、この状態で残っていて、終了時に落ちていた。
// 大域（static）に置くスレッドは、この型にする: 壊されるときに、待っていなければ、切り離す（プロセスの終了時は、スレッドは、もう止められている）。
#include <thread>
#include <utility>

namespace ranked
{
class ExitSafeThread
{
public:
    ExitSafeThread() = default;
    ~ExitSafeThread() { if (m_thread.joinable()) { m_thread.detach(); } }
    ExitSafeThread(const ExitSafeThread&) = delete;
    ExitSafeThread& operator=(const ExitSafeThread&) = delete;
    ExitSafeThread& operator=(std::thread&& t) { m_thread = std::move(t); return *this; }   // 動いているスレッドを持ったまま代入しないこと（std::thread と同じ）
    bool joinable() const { return m_thread.joinable(); }
    void join() { m_thread.join(); }

private:
    std::thread m_thread;
};
}
