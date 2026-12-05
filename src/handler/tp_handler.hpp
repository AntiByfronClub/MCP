#pragma once

#include "core/diagnostics/log.hpp"
#include "core/globals.hpp"
#include "core/scheduler/scheduler.hpp"

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

namespace TpHandler
{
inline void Initialize()
{
    static std::atomic<bool> g_Running{false};
    if (g_Running.exchange(true))
        return;

    std::thread([]()
    {
        LOG_INFO("TpHandler", "Starting");

        constexpr int kReadyPollMs    = 50;
        constexpr int kDeadPollMs     = 100;
        constexpr int kRejoinPollMs   = 500;
        constexpr int kMaxRejoinTries = 120;

        while (true)
        {
            while (!Shared::IsInitializedOnGame.load(std::memory_order_acquire))
                std::this_thread::sleep_for(std::chrono::milliseconds(kReadyPollMs));

            LOG_INFO("TpHandler", "Game ready");

            while (Shared::IsInitializedOnGame.load(std::memory_order_acquire))
                std::this_thread::sleep_for(std::chrono::milliseconds(kDeadPollMs));

            LOG_INFO("TpHandler", "Datamodel destroyed, waiting for rejoin");

            Shared::ExploitThread = nullptr;
            Shared::RobloxState   = nullptr;
            Shared::ScriptContext = 0;
            Shared::LastDataModel = 0;
            Shared::JobStepLocked.store(true, std::memory_order_release);

            bool Recovered = false;
            for (int I = 0; I < kMaxRejoinTries; ++I)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(kRejoinPollMs));
                if (Shared::IsInitializedOnGame.load(std::memory_order_acquire))
                {
                    Recovered = true;
                    break;
                }
            }

            if (!Recovered)
            {
                LOG_INFO("TpHandler", "Rejoin timed out, restarting loop");
                continue;
            }

            LOG_INFO("TpHandler", "Rejoined, draining teleport queue");

            std::vector<std::string> Queue;
            {
                std::lock_guard<std::mutex> Lock(Shared::TeleportQueueMutex);
                Queue = std::move(Shared::TeleportQueue);
                Shared::TeleportQueue.clear();
            }

            for (const std::string& Script : Queue)
                task_scheduler::RequestExecution(Script);

            LOG_INFO("TpHandler", "Done, resuming");
        }
    }).detach();
}
}
