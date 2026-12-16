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

## Findings from the consumer

Run `kova test tests/pure_kova/test_badge_contract.kova` from the checkout
root. All three tests passed with the stage1 self-hosted Kova 0.5.0 binary.

1. The worker completed while the badge still displayed 3. One UI poll
   exposed 42.
2. Driving only the second local manager first made 42 visible while one
   request was outstanding. Completing the older request left 42 visible.
3. Unmount invalidated the original ID immediately. Polling the queued
   reply after remount left 7 visible and the old ID absent.

Each case reached zero outstanding requests before manager destruction.
These checks exercise controlled scheduling, without measuring thread
latency or drawing a native frame.

A private MailboxCount and load passed the test runner but standalone
`kova check` and `kova lint` reported E0211 across the package boundary.
Making both public allowed all three commands to succeed. Lint still
warned about three unused test functions, three badge handles even after
unmount and drainage, and two unused imports in dependencies. The public
badge API showed no explicit release method. The warnings alone cannot
establish whether a leak occurred.

After the library fix I restored private visibility on both MailboxCount
and load. Standalone check and lint then exited successfully without E0211,
and all three tests passed. The same eight warnings remained. The checked-in
consumer keeps both declarations private to catch a recurrence.
