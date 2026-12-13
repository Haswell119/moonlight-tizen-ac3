using System;
using System.Threading;

namespace MoonlightWmpHost
{
    // Per-session gate for the persistent native surround-upmix FAILED state.
    // It is deliberately independent of Tizen MessagePort so its ordering rules
    // can be exercised by the .NET host harness.
    internal sealed class SurroundUpmixFailureCoordinator
    {
        internal const int FailedStatusBit = 16;
        private int _eventSent;

        internal bool CompletionSucceeded(int nativeSuccess, int currentStatus)
        {
            return nativeSuccess != 0 && (currentStatus & FailedStatusBit) == 0;
        }

        internal bool Poll(bool messagePortActive, Func<int> readStatus,
            Func<int> readFailureReason, Action resolvePendingRequests,
            Action<int> sendFailureEvent)
        {
            if (!messagePortActive || readStatus == null)
                return false;
            int status = readStatus();
            if ((status & FailedStatusBit) == 0)
                return false;
            int reason = readFailureReason != null ? readFailureReason() : 0;
            return TryDispatch(status, resolvePendingRequests,
                delegate { if (sendFailureEvent != null) sendFailureEvent(reason); });
        }

        internal bool PollDetailed(bool messagePortActive, Func<int> readStatus,
            Func<string> readFailureDetail, Action resolvePendingRequests,
            Action<string> sendFailureEvent)
        {
            if (!messagePortActive || readStatus == null)
                return false;
            int status = readStatus();
            if ((status & FailedStatusBit) == 0)
                return false;
            string detail = readFailureDetail != null ? readFailureDetail() : "0";
            if (String.IsNullOrEmpty(detail)) detail = "0";
            return TryDispatch(status, resolvePendingRequests,
                delegate { if (sendFailureEvent != null) sendFailureEvent(detail); });
        }

        internal bool TryDispatch(int status, int reason,
            Action resolvePendingRequests, Action<int> sendFailureEvent)
        {
            return TryDispatch(status, resolvePendingRequests,
                delegate { if (sendFailureEvent != null) sendFailureEvent(reason); });
        }

        private bool TryDispatch(int status, Action resolvePendingRequests,
            Action sendFailureEvent)
        {
            if ((status & FailedStatusBit) == 0)
                return false;
            if (Interlocked.CompareExchange(ref _eventSent, 1, 0) != 0)
                return false;
            try
            {
                if (resolvePendingRequests != null)
                    resolvePendingRequests();
                if (sendFailureEvent != null)
                    sendFailureEvent();
                return true;
            }
            catch
            {
                Volatile.Write(ref _eventSent, 0);
                throw;
            }
        }

        internal void Reset()
        {
            Volatile.Write(ref _eventSent, 0);
        }
    }
}
