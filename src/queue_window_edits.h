// SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
#pragma once
#include "queue_window.h"
#include <functional>
#include <set>

namespace queue_audio {
// Execute parent-window edits through the existing queue SOAP boundary. A
// parent may own multiple continuation URIs; all its segments move together.
// The room resolves uncertain replies against the verified input before returning.
class WindowEdits {
public:
    struct Parent { QueueWindow::Token token; std::vector<std::string> uris; };
    struct Snapshot { uint32_t update; std::vector<std::string> uris; };
    struct IO {
        std::function<Snapshot()> browse;
        std::function<void(uint32_t, unsigned, unsigned)> remove;
        // before is a one-based insertion ordinal, including an append at N+1.
        std::function<void(QueueWindow::Token, unsigned, unsigned)> insert;
        std::function<void(const std::string &)> log;
        std::function<void(const std::vector<QueueWindow::Token> &, uint32_t, unsigned)> insertMany{};
    };
private:
    IO io;
    static std::vector<std::string> flatten(const std::vector<Parent> &parents) {
        std::vector<std::string> uris;
        std::set<std::string> seen;
        for (const auto &parent : parents) {
            if (parent.uris.empty()) throw std::invalid_argument("window parent has no URI");
            for (const auto &uri : parent.uris) {
                if (uri.empty() || !seen.insert(uri).second) throw std::invalid_argument("window URI reused");
                uris.push_back(uri);
            }
        }
        return uris;
    }
    // Keep an increasing sequence through the audible token. Each gap costs
    // one range removal and one insertion per 16 rows, omitting empty sides.
    // On ties retain more rows so prefetched URIs stay in place when possible.
    static std::vector<bool> shuffleKeep(const std::vector<Parent> &rows,
                                         const std::vector<Parent> &wanted, uint64_t anchor) {
        const size_t n = rows.size();
        std::map<uint64_t, size_t> position;
        for (size_t i = 0; i < n; ++i) position[wanted[i].token] = i + 1;
        std::vector<size_t> target(n + 2), previous(n + 2);
        target.back() = n + 1;
        using Cost = std::pair<size_t, size_t>;
        std::vector<Cost> cost(n + 2, {2*n + 1, n});
        cost[0] = {0, 0};
        size_t first = 0;
        for (size_t i = 1; i <= n + 1; ++i) {
            if (i <= n) target[i] = position.at(rows[i - 1].token);
            for (size_t j = first; j < i; ++j) {
                if (target[j] >= target[i]) continue;
                const auto removed = i - j - 1;
                const auto added = target[i] - target[j] - 1;
                Cost candidate{cost[j].first + (removed != 0) + (added + 15)/16, cost[j].second + removed};
                if (candidate < cost[i]) {
                    previous[i] = j;
                    cost[i] = candidate;
                }
            }
            if (i <= n && rows[i - 1].token == anchor) first = i;
        }
        std::vector<bool> keep(n);
        for (auto i = previous.back(); i; i = previous[i]) keep[i - 1] = true;
        return keep;
    }

    // Work backwards to keep ordinals stable. Verify every revision and URI
    // before allowing another edit, including the first subsequent batch.
    void removeGaps(std::vector<Parent> &rows, const std::vector<bool> &keep) {
        auto observed = io.browse();
        if (observed.uris != flatten(rows)) throw std::runtime_error("shuffle ownership changed");
        for (size_t end = rows.size(); end;) {
            if (keep[end - 1]) {
                --end;
                continue;
            }
            auto begin = end;
            while (begin && !keep[begin - 1]) --begin;
            io.remove(observed.update, begin + 1, end - begin);
            rows.erase(rows.begin() + begin, rows.begin() + end);
            auto after = io.browse();
            if (after.update == observed.update || after.uris != flatten(rows))
                throw std::runtime_error("shuffle range removal unconfirmed");
            observed = std::move(after);
            end = begin;
        }
    }

public:
    // Only a complete permutation of unchanged single rows has this cost
    // model. Use the normal anchored editor for replacements and continuations.
    bool shuffle(std::vector<Parent> rows, const std::vector<Parent> &wanted, uint64_t anchor) {
        if (rows.size() != wanted.size() || !anchor) return false;
        std::map<uint64_t, std::string> uris;
        for (const auto &row : rows) {
            if (row.uris.size() != 1) return false;
            uris.emplace(row.token, row.uris.front());
        }
        if (!uris.count(anchor)) return false;
        for (const auto &row : wanted) {
            auto match = uris.find(row.token);
            if (match == uris.end() || row.uris.size() != 1 || match->second != row.uris.front()) return false;
            uris.erase(match);
        }
        const auto keep = shuffleKeep(rows, wanted, anchor);
        if (std::find(keep.begin(), keep.end(), false) == keep.end()) return true;
        removeGaps(rows, keep);
        apply(std::move(rows), wanted, anchor);
        return true;
    }

    explicit WindowEdits(IO callbacks) : io(std::move(callbacks)) {
        if (!io.browse || !io.remove || !io.insert) throw std::invalid_argument("window edit IO incomplete");
    }
    void apply(std::vector<Parent> current, const std::vector<Parent> &wanted,
               std::optional<QueueWindow::Token> anchor = {}) {
        auto expected = flatten(current);
        (void)flatten(wanted);
        std::vector<QueueWindow::Token> from, to;
        // A fresh LMS seek may replace one parent's immutable declaration.
        // Give only that old block a private plan identity; other blocks and
        // their URIs remain eligible for the anchored common subsequence.
        auto alias = UINT64_MAX;
        for (auto &parent : current) {
            const auto replacement = std::find_if(wanted.begin(), wanted.end(),
                [&](const auto &p) { return p.token == parent.token; });
            if (replacement != wanted.end() && replacement->uris != parent.uris) {
                if (anchor && *anchor == parent.token)
                    throw std::invalid_argument("cannot replace window anchor");
                while (std::any_of(current.begin(), current.end(), [&](const auto &p) { return p.token == alias; }) ||
                       std::any_of(wanted.begin(), wanted.end(), [&](const auto &p) { return p.token == alias; })) --alias;
                parent.token = alias--;
            }
            from.push_back(parent.token);
        }
        for (const auto &parent : wanted) {
            to.push_back(parent.token);
            const auto old = std::find_if(current.begin(), current.end(),
                [&](const auto &p) { return p.token == parent.token; });
            if (old != current.end() && old->uris != parent.uris)
                throw std::invalid_argument("continuation change needs explicit segment insertion");
        }
        const auto plan = QueueWindow::edits(from, to, anchor);
        const auto verify = [&](const Snapshot &snapshot) {
            if (snapshot.uris != expected) throw std::runtime_error("queue window ownership changed");
        };
        // Even a no-op plan must confirm ownership of the whole URI vector.
        verify(io.browse());
        for (size_t step = 0; step < plan.size(); ++step) {
            const auto &edit = plan[step];
            unsigned ordinal = 1;
            for (unsigned n = 0; n + 1 < edit.ordinal; ++n) ordinal += current.at(n).uris.size();
            const auto before = io.browse();
            verify(before);
            if (edit.kind == QueueWindow::Edit::Remove) {
                const auto &parent = current.at(edit.ordinal - 1);
                if (parent.token != edit.token) throw std::logic_error("window plan drift");
                const auto count = unsigned(parent.uris.size());
                io.remove(before.update, ordinal, count);
                expected.erase(expected.begin() + ordinal - 1, expected.begin() + ordinal - 1 + count);
                const auto after = io.browse();
                verify(after);
                if (after.update == before.update) throw std::runtime_error("queue window removal unconfirmed");
                current.erase(current.begin() + edit.ordinal - 1);
                if (io.log) io.log("queue window remove ordinal=" + std::to_string(ordinal) + " count=" + std::to_string(count));
            } else {
                const auto found = std::find_if(wanted.begin(), wanted.end(),
                    [&](const auto &parent) { return parent.token == edit.token; });
                if (found == wanted.end()) throw std::logic_error("window insertion missing");
                if (io.insertMany && found->uris.size() == 1) {
                    std::vector<Parent> batch{*found};
                    while (batch.size() < 16 && step + batch.size() < plan.size()) {
                        const auto &next = plan[step + batch.size()];
                        if (next.kind != QueueWindow::Edit::Insert || next.ordinal != edit.ordinal + batch.size()) break;
                        const auto row = std::find_if(wanted.begin(), wanted.end(), [&](const auto &p) { return p.token == next.token; });
                        if (row == wanted.end() || row->uris.size() != 1) break;
                        batch.push_back(*row);
                    }
                    std::vector<QueueWindow::Token> tokens;
                    for (const auto &row : batch) tokens.push_back(row.token);
                    io.insertMany(tokens, before.update, ordinal);
                    for (size_t n = 0; n < batch.size(); ++n)
                        expected.insert(expected.begin() + ordinal - 1 + n, batch[n].uris.front());
                    const auto after = io.browse(); verify(after);
                    if (after.update == before.update) throw std::runtime_error("queue batch insertion unconfirmed");
                    current.insert(current.begin() + edit.ordinal - 1, batch.begin(), batch.end());
                    step += batch.size() - 1;
                    if (io.log) io.log("queue window insert ordinal=" + std::to_string(ordinal) + " count=" + std::to_string(batch.size()));
                    continue;
                }
                auto update = before.update;
                for (unsigned segment = 0; segment < found->uris.size(); ++segment) {
                    // AddURIToQueue has no UpdateID input. A fresh Browse and
                    // exact vector verification surround each single enqueue.
                    const auto latest = io.browse();
                    verify(latest);
                    if (latest.update != update) throw std::runtime_error("queue window revision changed");
                    io.insert(edit.token, segment, ordinal + segment);
                    expected.insert(expected.begin() + ordinal - 1 + segment, found->uris[segment]);
                    const auto after = io.browse();
                    verify(after);
                    if (after.update == update) throw std::runtime_error("queue window insertion unconfirmed");
                    update = after.update;
                }
                current.insert(current.begin() + edit.ordinal - 1, *found);
                if (io.log) io.log("queue window insert ordinal=" + std::to_string(ordinal) + " count=" + std::to_string(found->uris.size()));
            }
        }
    }
};
} // namespace queue_audio
