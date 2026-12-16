# AsyncBadge from a consumer's perspective

## Predictions before running

I read the public signatures and documentation comments for AsyncBadge and
CountSource. My example shows the unread count for mailbox 40. A source adds
the number of new messages to its supplied key, making a wrong key observable.

- Mounting with 3 should show 3 immediately. An admitted refresh with offset
  2 should leave 3 visible until the UI pumps the result, then show 42.
- If two requests are admitted and the second finishes first, its count
  should survive the late completion of the first. I infer this from the
  comment about earlier tickets remaining eligible after failed admission.
- If a worker finishes just before unmount and the UI has yet to pump,
  the retired ID should immediately read as absent. A new mount should keep
  its own initial count when the pending reply is processed.
- I will keep managers alive until in_flight reaches zero, and use local
  managers to control completion order without sleeps.

## Questions left by the signatures

Does pump count inspected, completed or applied requests? Which outcomes
increment discarded? Does a None from load preserve the current value?
Can mount replace an active slot? The example avoids relying on these
details by checking visible values and unmounting before reuse.
