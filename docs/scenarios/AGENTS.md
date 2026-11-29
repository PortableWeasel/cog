# Scenario traces

Walk the flow from the user event or incoming frame to the observable result. Name the component that owns each state transition and the public header that declares each call.

For failures, record where an effect can first occur, what survives restart, and which action can safely be retried. Link the executable scenario or fixture that exercises that boundary. Keep design coverage and the result of an actual run identifiable separately.
