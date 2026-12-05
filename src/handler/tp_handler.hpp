#pragma once

#include "core/diagnostics/log.hpp"
#include "core/globals.hpp"
#include "core/scheduler/scheduler.hpp"
#include "utils/utils.hpp"

#include <Windows.h>

#include <atomic>
#include <chrono>
#include <thread>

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

        while (true)
        {
            task_scheduler::TeleportHandler();

            LOG_INFO("TpHandler", "Datamodel destroyed, waiting for rejoin");

            constexpr int kMaxRetries    = 60;
            constexpr int kRetryDelayMs  = 500;

            bool Recovered = false;
            for (int I = 0; I < kMaxRetries; ++I)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(kRetryDelayMs));

                if (task_scheduler::IsDataModelReady())
                {
                    Recovered = true;
                    break;
                }
            }

            if (!Recovered)
            {
                LOG_INFO("TpHandler", "Datamodel did not recover in time, retrying loop");
                std::this_thread::sleep_for(std::chrono::milliseconds(1000));
                continue;
            }

            LOG_INFO("TpHandler", "Datamodel ready, reinitializing");

            task_scheduler::Reinitialize();

            LOG_INFO("TpHandler", "Reinitialized, resuming");
        }
    }).detach();
}
}
