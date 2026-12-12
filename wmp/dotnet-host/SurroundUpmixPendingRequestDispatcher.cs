using System;
using System.Collections.Generic;

namespace MoonlightWmpHost
{
    internal sealed class SurroundUpmixDispatchResult
    {
        internal int Attempted { get; private set; }
        internal int Delivered { get; private set; }
        internal int Failed { get; private set; }

        internal void RecordAttempt() { Attempted++; }
        internal void RecordDelivered() { Delivered++; }
        internal void RecordFailed() { Failed++; }
    }

    // Isolates MessagePort response failures so one bad delivery cannot prevent
    // later pending requests from being attempted or suppress the FAILED event.
    internal static class SurroundUpmixPendingRequestDispatcher
    {
        internal static SurroundUpmixDispatchResult Dispatch<T>(
            IEnumerable<T> requests, Action<T> respond, Action<T, Exception> onFailure)
        {
            var result = new SurroundUpmixDispatchResult();
            if (requests == null || respond == null)
                return result;

            foreach (T request in requests)
            {
                result.RecordAttempt();
                try
                {
                    respond(request);
                    result.RecordDelivered();
                }
                catch (Exception ex)
                {
                    result.RecordFailed();
                    if (onFailure != null)
                    {
                        try { onFailure(request, ex); }
                        catch { /* Diagnostics must not interrupt remaining responses. */ }
                    }
                }
            }
            return result;
        }
    }
}
