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
            return TryDispatch(status, reason, resolvePendingRequests, sendFailureEvent);
        }

        internal bool TryDispatch(int status, int reason,
            Action resolvePendingRequests, Action<int> sendFailureEvent)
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
                    sendFailureEvent(reason);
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
