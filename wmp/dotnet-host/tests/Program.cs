using System;
using System.Collections.Generic;
using System.Threading;
using MoonlightWmpHost;

namespace MoonlightWmpHost
{
    // The test harness exercises only the injected cache-flush policy; it does
    // not execute the device-specific logging or ARM syscalls.
    internal static class Log
    {
        internal static void Trace(string message) { }
        internal static void Info(string message) { }
        internal static void Error(string message) { }
    }
}

internal static class Program
{
    private static int _assertions;

    private static void Check(bool condition, string message)
    {
        _assertions++;
        if (!condition) throw new Exception("FAIL: " + message);
    }

    private static void TestFailureWithoutPendingRequest()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        int events = 0;
        bool dispatched = coordinator.Poll(true, delegate { return 16; },
            delegate { return 6; }, null,
            delegate(int reason) { Check(reason == 6, "failure reason"); events++; });
        Check(dispatched && events == 1, "failure without pending request emits one event");
    }

    private static void TestPendingResponsePrecedesEvent()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        var order = new List<string>();
        bool dispatched = coordinator.Poll(true, delegate { return 16; },
            delegate { return 3; },
            delegate { order.Add("response:false:id=73"); },
            delegate(int reason) { order.Add("event:reason=" + reason); });
        Check(dispatched, "pending failure dispatched");
        Check(order.Count == 2, "response and event count");
        Check(order[0] == "response:false:id=73", "pending response first with original ID");
        Check(order[1] == "event:reason=3", "unsolicited event second");
    }

    private static void TestNoMessagePort()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        bool messagePortActive = false;
        int sends = 0;
        int statusReads = 0;
        int nativeStatus = 16;
        bool dispatched = coordinator.Poll(messagePortActive,
            delegate { statusReads++; return nativeStatus; },
            delegate { return 2; }, null,
            delegate(int reason) { sends++; });
        Check(!dispatched, "no MessagePort skips failure polling");
        Check(statusReads == 0, "no MessagePort does not query native state");
        Check((nativeStatus & 16) != 0, "native FAILED status remains queryable");
        Check(sends == 0, "no MessagePort means no sends");
    }

    private static void TestRepeatedNotificationIsSingle()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        int events = 0;
        coordinator.Poll(true, delegate { return 16; }, delegate { return 4; },
            null, delegate { events++; });
        coordinator.Poll(true, delegate { return 16; }, delegate { return 4; },
            null, delegate { events++; });
        coordinator.Poll(true, delegate { return 16; }, delegate { return 4; },
            null, delegate { events++; });
        Check(events == 1, "repeated polls produce one event");
    }

    private static void TestNewSessionResetsNotification()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        int events = 0;
        coordinator.Poll(true, delegate { return 16; }, delegate { return 4; },
            null, delegate { events++; });
        coordinator.Reset();
        coordinator.Poll(true, delegate { return 16; }, delegate { return 4; },
            null, delegate { events++; });
        Check(events == 2, "new session can emit its own event");
    }

    private static void TestCompletionFailureRace()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        int failedStatus = 16;
        bool completionSucceeded = coordinator.CompletionSucceeded(1, failedStatus);
        Check(!completionSucceeded, "completion after FAILED cannot report success");

        // Exercise both serializations of the race: completion linearized before
        // FAILED may complete; once FAILED is published, a later completion fails.
        bool completedBeforeFailure = coordinator.CompletionSucceeded(1, 0);
        failedStatus = 16;
        bool completedAfterFailure = coordinator.CompletionSucceeded(1, failedStatus);
        Check(completedBeforeFailure, "completion before FAILED remains valid");
        Check(!completedAfterFailure, "completion after FAILED is rejected");
    }

    private static void TestRespondExceptionDoesNotLoseRequestsOrFailureEvent()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        var pendingIds = new List<int> { 101, 102, 103, 104, 105 };
        var attempted = new List<int>();
        var delivered = new List<int>();
        var failed = new List<int>();
        int failureEvents = 0;

        bool dispatched = coordinator.Poll(true, delegate { return 16; },
            delegate { return 0; },
            delegate
            {
                SurroundUpmixPendingRequestDispatcher.Dispatch(
                    pendingIds,
                    delegate(int id)
                    {
                        attempted.Add(id);
                        if (id == 103)
                            throw new InvalidOperationException("injected Respond failure");
                        delivered.Add(id);
                    },
                    delegate(int id, Exception ex) { failed.Add(id); });
            },
            delegate(int reason)
            {
                Check(reason == 0, "FAILED event retains zero reason");
                failureEvents++;
            });

        Check(dispatched, "FAILED dispatch completes despite one response exception");
        Check(attempted.Count == 5, "all five Respond calls are attempted");
        Check(attempted[0] == 101 && attempted[1] == 102 &&
            attempted[2] == 103 && attempted[3] == 104 && attempted[4] == 105,
            "Respond attempts preserve all original request IDs and order");
        Check(delivered.Count == 4, "four non-throwing responses are delivered");
        Check(failed.Count == 1 && failed[0] == 103,
            "only the third Respond call is recorded as failed");
        Check(failureEvents == 1, "FAILED event is not lost after Respond throws");

        // A second poll must not retry or duplicate any response/event in this session.
        coordinator.Poll(true, delegate { return 16; }, delegate { return 0; },
            delegate
            {
                SurroundUpmixPendingRequestDispatcher.Dispatch(
                    pendingIds, delegate(int id) { attempted.Add(id); },
                    delegate(int id, Exception ex) { failed.Add(id); });
            },
            delegate { failureEvents++; });
        Check(attempted.Count == 5, "no request is responded twice after terminal dispatch");
        Check(failureEvents == 1, "terminal FAILED event remains one-shot");
    }


    private static void TestDetailedFailureDiagnostic()
    {
        var coordinator = new SurroundUpmixFailureCoordinator();
        string eventDetail = null;
        bool dispatched = coordinator.PollDetailed(true,
            delegate { return 16; },
            delegate { return "6:138:-22"; },
            null,
            delegate(string detail) { eventDetail = detail; });
        Check(dispatched, "structured diagnostic dispatches");
        Check(eventDetail == "6:138:-22",
            "structured diagnostic preserves code, stage and original AVERROR");

        var optionCoordinator = new SurroundUpmixFailureCoordinator();
        string optionDetail = null;
        optionCoordinator.PollDetailed(true, delegate { return 16; },
            delegate { return "6:133:-22"; }, null,
            delegate(string detail) { optionDetail = detail; });
        Check(optionDetail == "6:133:-22",
            "individual AVOption setter stages retain the structured failure format");

        var legacyCoordinator = new SurroundUpmixFailureCoordinator();
        string legacyDetail = null;
        legacyCoordinator.PollDetailed(true, delegate { return 16; },
            delegate { return "6"; }, null,
            delegate(string detail) { legacyDetail = detail; });
        Check(legacyDetail == "6",
            "code-only diagnostic remains compatible with older native engines");
    }

    private static void TestCacheFlushRecovery()
    {
        int prepares = 0;
        int calls = 0;
        ManualLoader.FlushWithRecovery(
            delegate { calls++; return calls == 1 ? -1 : 0; },
            delegate { return 14; },
            delegate { prepares++; });
        Check(calls == 2 && prepares == 2,
            "EFAULT triggers a fresh page preparation and one retry");

        prepares = 0;
        calls = 0;
        bool failed = false;
        try
        {
            ManualLoader.FlushWithRecovery(
                delegate { calls++; return -1; },
                delegate { return 14; },
                delegate { prepares++; });
        }
        catch (InvalidOperationException ex)
        {
            failed = ex.Message == "cacheflush failed: errno 14";
        }
        Check(failed, "persistent EFAULT is surfaced after bounded retries");
        Check(calls == 3 && prepares == 3,
            "persistent EFAULT is limited to three attempts");

        prepares = 0;
        calls = 0;
        failed = false;
        try
        {
            ManualLoader.FlushWithRecovery(
                delegate { calls++; return -1; },
                delegate { return 22; },
                delegate { prepares++; });
        }
        catch (InvalidOperationException ex)
        {
            failed = ex.Message == "cacheflush failed: errno 22";
        }
        Check(failed, "non-EFAULT errors are preserved");
        Check(calls == 1 && prepares == 1,
            "non-EFAULT errors are not retried");

        prepares = 0;
        calls = 0;
        ManualLoader.FlushWithRecovery(
            delegate { calls++; return 0; },
            delegate { return 0; },
            delegate { prepares++; });
        Check(calls == 1 && prepares == 1,
            "successful cache flush does not retry");
    }

    private static int Main()
    {
        TestFailureWithoutPendingRequest();
        TestPendingResponsePrecedesEvent();
        TestNoMessagePort();
        TestRepeatedNotificationIsSingle();
        TestNewSessionResetsNotification();
        TestCompletionFailureRace();
        TestRespondExceptionDoesNotLoseRequestsOrFailureEvent();
        TestDetailedFailureDiagnostic();
        TestCacheFlushRecovery();
        Console.WriteLine("PASS: " + _assertions + " host failure coordinator assertions");
        return 0;
    }
}
