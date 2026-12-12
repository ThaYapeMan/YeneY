// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#include "navigation_shadow.h"
#include <cassert>
#include <cstdio>
using Shadow = bridge::NavigationShadow;
using Event = Shadow::Event;
constexpr Event row{Shadow::Speaker, Shadow::Track, 2};
constexpr Event indexOne{Shadow::LMS, Shadow::Track, 1};

void roundTrips() {
    Shadow s;
    auto press = s.report(row, 0);
    assert(press.verdict == Shadow::NewsSpeaker);
    s.send(indexOne, indexOne, press.cause, 1);
    auto answer = s.report(indexOne, 20);
    assert(answer.verdict == Shadow::Echo && answer.cause == press.cause);
    auto jump = s.report(indexOne, 30);
    assert(jump.verdict == Shadow::NewsLms);
    s.send(row, row, jump.cause, 31);
    assert(s.report(row, 32).verdict == Shadow::Echo);
    auto follower = s.report({Shadow::LMS, Shadow::Track, 2}, 33);
    assert(s.report({Shadow::Speaker, Shadow::Track, 3}, 34, follower.cause).verdict == Shadow::Natural);
    assert(s.counts.echo == 2 && s.counts.natural == 1 && s.counts.news == 3);
}

void concurrentMoves() {
    Shadow s;
    auto first = s.report(row, 0);
    s.send(indexOne, indexOne, first.cause, 1);
    auto second = s.report({Shadow::Speaker, Shadow::Track, 3}, 2);
    Event indexTwo{Shadow::LMS, Shadow::Track, 2};
    assert(s.send(indexTwo, indexTwo, second.cause, 3).cause == first.cause);
    assert(s.counts.overlap == 1);
    assert(s.report({Shadow::LMS, Shadow::Pause}, 4).verdict == Shadow::NewsLms);
    assert(s.at(0).state == Shadow::Overtaken);
    assert(s.report(indexOne, 5).verdict == Shadow::Late);
    s.send(indexOne, indexOne, second.cause, 6);
    s.send(indexOne, indexOne, second.cause, 7);
    assert(s.report(indexOne, 8).verdict == Shadow::Multiple);
    assert(s.counts.unclear == 2 && s.counts.overlap == 1);
}

void bounds() {
    Shadow s;
    s.send(row, row, s.cause(), 0);
    s.expire(Shadow::limit - 1);
    assert(s.at(0).state == Shadow::Open);
    assert(s.report(row, Shadow::limit).verdict == Shadow::Late);
    assert(s.at(0).state == Shadow::Unknown);
    Shadow history;
    history.send(row, row, history.cause(), 0);
    for (unsigned i = 1; i <= 64; ++i) {
        history.send(indexOne, indexOne, history.cause(), i);
        assert(history.report(indexOne, i).verdict == Shadow::Echo);
    }
    assert(history.size() == 64 && history.at(0).number == 1 && history.at(1).number == 3);
    assert(history.at(63).number == 65);
}

int main() {
    roundTrips();
    concurrentMoves();
    bounds();
    std::puts("PASS navigation shadow verdicts, causes, expiry and eviction");
}
