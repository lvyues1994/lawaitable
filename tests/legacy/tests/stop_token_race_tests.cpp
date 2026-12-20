// stop_possible() 与"最后一个 stop_source 请求停止后析构"交错时不丢回调。
//
// 竞态窗口只有两次原子读之间那一点，靠多线程碰运气抓不到（换回旧的读顺序跑
// 20 × 5000 轮一次也没失败过）。这里用 stop_token.hpp 的测试钩子把交错钉死：钩子在
// stopPossible() 的两次读之间扮演另一个线程——request_stop()，然后析构最后一个
// stop_source。读顺序错了，正在构造的 stop_callback 就不会注册，回调永远不被调用。

#include <cstdlib>
#include <iostream>
#include <memory>

namespace {
void (*stopPossibleHook)() = nullptr;
int stopPossibleHookCalls = 0;
} // namespace

#define CO2_DETAIL_STOP_POSSIBLE_TEST_HOOK()                                           \
    (++stopPossibleHookCalls,                                                          \
     stopPossibleHook != nullptr ? stopPossibleHook() : static_cast<void>(0))

#include "co2/stop_token.hpp"

namespace {

void fail(char const* expression, int line) {
    std::cerr << "check failed at line " << line << ": " << expression << '\n';
    std::exit(EXIT_FAILURE);
}

#define CHECK(expression)                                                              \
    do {                                                                               \
        if (not(expression)) fail(#expression, __LINE__);                              \
    } while (false)

std::unique_ptr<co2::stop_source> lastSource;

void requestStopAndDestroyTheLastSource() {
    stopPossibleHook = nullptr; // 只注入一次
    CHECK(lastSource->request_stop());
    lastSource.reset();
}

void aCallbackRegisteredWhileTheLastSourceStopsAndDiesStillRuns() {
    lastSource.reset(new co2::stop_source{});
    auto const token = lastSource->get_token();
    stopPossibleHookCalls = 0;
    stopPossibleHook = &requestStopAndDestroyTheLastSource;

    auto invoked = false;
    co2::stop_callback<> callback{token, [&invoked] { invoked = true; }};

    CHECK(stopPossibleHookCalls >= 1); // 交错确实被注入了，不是空跑
    CHECK(lastSource == nullptr);
    CHECK(token.stop_requested());
    CHECK(invoked); // 停止已经请求：回调在 stop_callback 的构造函数里同步执行
}

// 对照：没有注入时，已析构全部 source 且从未请求的 token 不可能再停止。
void withoutTheInterleavingStopPossibleFollowsTheLastSource() {
    stopPossibleHook = nullptr;
    auto source = std::unique_ptr<co2::stop_source>{new co2::stop_source{}};
    auto const token = source->get_token();
    CHECK(token.stop_possible());
    source.reset();
    CHECK(not token.stop_possible());
}

} // namespace

int main() {
    aCallbackRegisteredWhileTheLastSourceStopsAndDiesStillRuns();
    withoutTheInterleavingStopPossibleFollowsTheLastSource();
    return 0;
}
