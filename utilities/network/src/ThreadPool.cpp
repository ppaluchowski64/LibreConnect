#include <ThreadPool.h>
#include <DebugLog.h>
#include <algorithm>

ThreadPool* ThreadPool::s_instance{nullptr};
std::once_flag ThreadPool::s_flag{};

void ThreadPool::Initialize() {
    Debug::Log("ThreadPool: initialize");
    s_instance = new ThreadPool();
    s_instance->StartImpl();
}

void ThreadPool::StartImpl() {
    std::lock_guard<std::mutex> lock(s_instance->m_mutex);

    if (!s_instance->m_threads.empty()) {
        Debug::Log("ThreadPool: start skipped (threads already running)");
        return;
    }

    if (s_instance->m_context.stopped()) {
        Debug::Log("ThreadPool: restarting IO context");
        s_instance->m_context.restart();
    }

    if (!s_instance->m_workGuard.has_value() || !s_instance->m_workGuard->owns_work()) {
        Debug::Log("ThreadPool: recreating work guard");
        s_instance->m_workGuard.emplace(asio::make_work_guard(s_instance->m_context));
    }

    unsigned int threadCount = std::thread::hardware_concurrency();
    if (threadCount == 0) {
        Debug::LogWarning("ThreadPool: hardware_concurrency returned 0, using 2 threads");
        threadCount = 2;
    }
#ifdef MOBILE_DEVICE
    threadCount = std::clamp(threadCount, 2u, 4u);
#else
    threadCount = std::clamp(threadCount, 2u, 8u);
#endif

    s_instance->m_threads.reserve(threadCount);
    Debug::Log("ThreadPool: starting {} worker threads", threadCount);

    for (unsigned int i = 0; i < threadCount; ++i) {
        s_instance->m_threads.emplace_back([]() {
            while (true) {
                try {
                    s_instance->m_context.run();
                    break;
                } catch (const std::exception& error) {
                    Debug::LogError("ThreadPool: I/O handler failed: {}", error.what());
                } catch (...) {
                    Debug::LogError("ThreadPool: I/O handler failed with an unknown exception");
                }
            }
        });
    }
}

ThreadPool::ThreadPool()
    : m_workGuard(std::in_place, asio::make_work_guard(m_context)) {}

IOContext& ThreadPool::GetContext() {
    std::call_once(s_flag, Initialize);
    return s_instance->m_context;
}

void ThreadPool::Stop() {
    std::call_once(s_flag, Initialize);

    std::vector<std::thread> threadsToJoin;
    {
        std::lock_guard<std::mutex> lock(s_instance->m_mutex);
        Debug::Log("ThreadPool: stopping ({} threads)", s_instance->m_threads.size());
        s_instance->m_workGuard.reset();
        s_instance->m_context.stop();
        threadsToJoin = std::move(s_instance->m_threads);
        s_instance->m_threads.clear();
    }

    for (auto& thread : threadsToJoin) {
        if (thread.joinable()) {
            thread.join();
        }
    }
    Debug::Log("ThreadPool: stopped");
}

void ThreadPool::Start() {
    std::call_once(s_flag, Initialize);
    Debug::Log("ThreadPool: start requested");
    StartImpl();
}
