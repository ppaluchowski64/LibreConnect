#ifndef AWAITABLE_FLAG_H_
#define AWAITABLE_FLAG_H_

#include <asio.hpp>
#include <asio/awaitable.hpp>
#include <asio/steady_timer.hpp>
#include <asio/strand.hpp>
#include <chrono>
#include <atomic>
#include <memory>

class AwaitableFlag {
public:
    enum class Result : bool {
        TIMEOUT,
        SUCCESS
    };

    explicit AwaitableFlag(const asio::any_io_executor& executor)
        : m_state(std::make_shared<State>(executor)) {}

    void Reset() {
        m_state->flag.store(false, std::memory_order_seq_cst);
    }

    void Signal() {
        m_state->flag.store(true, std::memory_order_seq_cst);
        if (m_state->waiting.load(std::memory_order_seq_cst)) {
            std::shared_ptr<State> state = m_state;
            auto strand = state->strand;
            asio::post(strand, [state = std::move(state)]() {
                state->timer.cancel();
            });
        }
    }

    asio::awaitable<Result> Wait(const std::chrono::time_point<std::chrono::steady_clock> timeout = asio::steady_timer::time_point::max()) {
        if (TryConsume()) {
            co_return Result::SUCCESS;
        }

        std::shared_ptr<State> state = m_state;
        co_return co_await asio::co_spawn(
            state->strand,
            WaitOnStrand(state, timeout),
            asio::use_awaitable
        );
    }

    template <typename Rep, typename Period>
    asio::awaitable<Result> WaitFor(const std::chrono::duration<Rep, Period>& timeout) {
        const auto timeoutDuration = std::chrono::duration_cast<std::chrono::steady_clock::duration>(timeout);
        co_return co_await Wait(std::chrono::steady_clock::now() + timeoutDuration);
    }

private:
    struct State {
        explicit State(const asio::any_io_executor& executor)
            : strand(asio::make_strand(executor)), timer(strand) {}

        asio::strand<asio::any_io_executor> strand;
        asio::steady_timer timer;
        std::atomic<bool> flag{false};
        std::atomic<bool> waiting{false};
    };

    struct WaitingGuard {
        std::atomic<bool>& waiting;
        ~WaitingGuard() {
            waiting.store(false, std::memory_order_release);
        }
    };

    static asio::awaitable<Result> WaitOnStrand(
        const std::shared_ptr<State> state,
        const std::chrono::time_point<std::chrono::steady_clock> timeout
    ) {
        const bool hasTimeout = timeout != asio::steady_timer::time_point::max();
        WaitingGuard guard{state->waiting};

        while (true) {
            state->waiting.store(true, std::memory_order_seq_cst);
            if (state->flag.exchange(false, std::memory_order_seq_cst)) {
                co_return Result::SUCCESS;
            }

            if (hasTimeout && std::chrono::steady_clock::now() >= timeout) {
                co_return Result::TIMEOUT;
            }

            state->timer.expires_at(timeout);

            asio::error_code errorCode;
            co_await state->timer.async_wait(asio::redirect_error(asio::use_awaitable, errorCode));

            if (state->flag.exchange(false, std::memory_order_seq_cst)) {
                co_return Result::SUCCESS;
            }

            if (errorCode != asio::error::operation_aborted && hasTimeout && std::chrono::steady_clock::now() >= timeout) {
                co_return Result::TIMEOUT;
            }
        }
    }

    bool TryConsume() {
        return m_state->flag.exchange(false, std::memory_order_seq_cst);
    }

    std::shared_ptr<State> m_state;
};

#endif//AWAITABLE_FLAG_H_
