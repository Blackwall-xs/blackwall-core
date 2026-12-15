# Command queues and PresentX

Study E3 ([task file](../tasks/studies/E03-queues-presentx.md), issue #12).
What the console's command queue does, how its method table is mapped without
recording game data, and how its present call becomes a frame on a PC.

**Overall evidence level: B.** The method is documented but not executed
against the title in this study; the queue and present behaviour rests on
Microsoft's public documentation and public GDK samples, which agree with each
other. Claims that only third-party translation layers report are marked C,
and nothing here describes what this title actually calls.

## 1. What this report deliberately does not contain

`AGENTS.md` section 4 puts everything taken from a game in the never-commit
list: executables, decompiled code, strings, tables, captures. A method table
mapping is such a table. Therefore:

- No method index, slot number, byte offset, structure size, enum value or
  address appears here, and none may be added later. The indices live in the
  run logs on the machine that produced them and stop there.
- Methods are named by role (`ExecuteCommandLists` variant, `PresentX`) or by
  the public API they correspond to on PC, never by position.
- Nothing in this file was produced by reading the title's executable. The
  sources are in section 10.

The task's acceptance criteria depend on that discipline, not on the numbers.

## 2. How the queue is created, and why it matters

The title receives its queue from the GDK device, not from DXGI:

- The device comes from the console creation entry point with a parameter
  block that reserves ring and scratch memory for the graphics and compute
  queues. Public sample code sets those sizes before it creates anything.
- Queues then come from the public `CreateCommandQueue` call, or from
  `CreateCommandQueue1` on Series consoles, which adds a creator ID so the
  runtime can group queues belonging to one component.
- The result is a queue object whose pointer type is `ID3D12CommandQueue *` in
  the title's own code. Public samples call `PresentX` through exactly that
  pointer type, so the console methods are reached through the same object,
  past the documented interface.

The PC queue is an opaque COM object created by `ID3D12Device` and implemented
inside `d3d12.dll`. The console queue is a COM object with the same documented
prefix plus console methods, implemented by the console runtime and backed by
engines the title never names directly. That difference is the whole problem:
the public prefix can be forwarded as is, the rest has to be recognised and
either implemented or refused.

**Evidence: B** (public sample code for the creation path; Microsoft's Series
console `CreateCommandQueue1` page for the creator ID; both agree that the
queue pointer is the documented interface).

## 3. Method and tooling for mapping the queue's method table

The goal is a role for every method the title calls, with no game data leaving
the machine. The method below reaches that without disassembling the title.

### 3.1 Instrument, do not read

The title is never analysed statically. Instead the runner returns a proxy
object from the queue creation call:

1. Allocate a method table wide enough for any plausible console layout, one
   page, filled with the same logging thunk.
2. The proxy stores the real object pointer and the real table pointer beside
   its own table, so a recognised entry can chain to the real method.
3. Every thunk records: the position it was reached at, the raw argument
   registers, the caller's return address, the return value, and the frame
   counter when the process has one. Nothing is decoded, nothing is copied
   out, and the table is never written back to the title.

An entry that is not understood returns a controlled failure instead of
faulting. A fault inside the title is a crash in the title's own frame loop
and tells us nothing about which argument meant what; a controlled failure
plus a log line does.

### 3.2 Classify by call shape

Argument shape is enough to separate the queue methods, because they do not
overlap:

| Shape seen at the call | Role | Confidence |
|---|---|---|
| fence pointer and a monotonic 64-bit value, immediately after a submission | `Signal` family | high |
| fence pointer and a value that matches an earlier signal | `Wait` family | high |
| a count and a pointer to an array of command list objects | `ExecuteCommandLists` family | high |
| a count, a pointer to plane parameters, and an optional pointer to present parameters | `PresentX` | high, confirmed in 3.4 |
| a single out pointer receiving a frequency | timestamp frequency query | high |
| a single out pointer receiving a description block | queue description query | high |
| two out pointers sampled at the same instant | clock calibration | medium |
| a marker or event string, no other argument of consequence | debug marker | medium |
| a fence, a value, and one extra word | signal with flush flags, console variant | medium, see section 5 |

Two families share the count-and-array shape, which is why a real title can
submit through a method the public interface also has. They are told apart by
the extra words after the array, not by the count.

### 3.3 Disambiguate the console variants

A console-only variant of a documented method shows up as the documented
argument list plus trailing words. Two rules keep that from being guesswork:

- The trailing words are logged, never asserted. If a title only ever passes
  zero there, the runner can omit them; if it passes something else, the log
  says so and the role stays open.
- The same call is compared against the public method's documented behaviour,
  so a variant that is only "the same thing plus cache flags" can start as a
  forward to the public call and be refined when a log disagrees.

### 3.4 Confirm each role by substitution

Each classification is proven by changing what the runner does and watching
one observable:

- Stub a candidate present call so it only logs. If the frame loop keeps
  running and the window never changes, the candidate is the present path.
- Make the same candidate copy one plane into a swap chain. If frames appear,
  the role is confirmed and the plane count from the log says how many planes
  the title thinks it has.
- Stub a candidate `Signal` so it does nothing. Fences stop advancing and the
  title stalls on its own wait, which confirms the family without knowing the
  position.
- Cross-check the present call against the frame clock: the token the title
  took from its frame event wait is the token it passes in the plane
  parameters. A call that carries that token is the present call, not a
  texture copy that happens to take three arguments.

### 3.5 Tooling

| Tool | Use |
|---|---|
| The runner's own logging proxy | primary instrument: table, thunks, call log, per-frame counters |
| WinDbg or cdb with a public symbol path | symbolise crashes inside the runner and check object lifetimes inside our own process |
| PIX on the PC build | confirm what the runner submitted, and that the copy into the swap chain is a single blit |
| A window-capture harness or the runner's own frame counter | the observable for 3.4: is a new frame on screen |
| `dumpbin /imports` and the public headers | confirm which entry points the title takes, and which queue methods the documented interface implies |

No disassembler and no debugger inside the title. Everything is observed
through an object the runner handed out.

**Evidence: B** for the method (it is the method public translation layers
document for the same interface, and it needs no game data), **C** for the
specific shape classes above, which are inferred from the documented
signatures rather than measured against this title.

## 4. ExecuteCommandLists on the console

### 4.1 What the documented call guarantees

From the public documentation, and inherited unchanged by the console variant:

- Two successive submissions from the same or different threads are ordered:
  the first workload completes before the second begins.
- A single call with several lists may let the driver overlap them, because the
  runtime knows nothing is inserted between them. A fence signal or wait
  between two calls is a barrier; putting work in one call is a permission to
  overlap.
- The runtime validates at submission: a bundle is dropped, a list not yet
  closed is dropped, a list whose allocator was reset after closing removes the
  device, a list still being read by the GPU removes the device.
- Resource state is validated against the transitions recorded in the list.
- The call returns nothing. There is no success path to check.

The practical consequence for the runner is that submission has to be the
place where our bookkeeping is checked, because the only failure signal on the
PC side is a removed device.

### 4.2 The console variant

Public samples present and submit through the documented call. The console
runtime additionally exposes a submission entry point that carries extra words
after the count and the list array, reported by public translation layers as a
pair of flags and a value. What it is for is consistent with the console's
model: the title can tell the runtime something about the submission that PC
D3D12 expresses elsewhere, at the moment of submission.

For the runner the safe reading is:

- Count and array are the contract. Everything else is optional.
- The extra words are logged and ignored until a log shows the title depending
  on them.
- If a title submits only through the variant, the variant is the submission
  path to implement first, and it forwards to the documented call.

**Evidence: A** for the documented call's semantics (public documentation),
**B** for "count and array are the same on console" (public samples submit the
same way and present from the same queue object), **C** for the extra words and
their meaning (prior art only, not measured here).

## 5. Signal and Wait

Both are queued operations and both return immediately; they act on the GPU's
timeline, not the CPU's.

- **Signal** sets a fence to a value from the GPU side, at the point in the
  queue where the call was recorded. It is how a queue publishes "everything
  before this point is done".
- **Wait** blocks the queue until the fence reaches or exceeds the value. It
  returns as soon as it is queued, so the caller never blocks.
- A CPU-side wait is a different call pair: read the completed value, and if
  it is short, ask the fence to signal an event at a value and wait on that
  event. The CPU never spins on the fence in a well-behaved title.

The console adds a signal variant that takes an extra word, described by prior
art as cache flush options. That is plausible for a console with unified
memory: a queue may need to publish writes that the host cache still holds
before another engine consumes them. The runner does not need to implement
cache control, because the PC runtime does its own visibility work at
submission, but it must not drop the call: a dropped signal leaves the title
waiting forever, which looks like a hang, not a wrong image.

Two rules follow for the runner:

1. Map the console signal to the documented signal, pass the value through
   unchanged, and ignore the flush word after logging it.
2. Keep one fence per title fence object, and preserve the value the title
   assigned. Never renumber: the title compares its own values.

**Evidence: B** for the semantics and the mapping (public documentation plus
public sample usage), **C** for the flush word.

## 6. PresentX

### 6.1 Where it sits

On the console there is no DXGI swap chain in a title's frame loop. The title
renders into display-plane resources it owns and hands them to the queue with
one call. Public sample code does exactly that: no swap chain is created, and
the present call is the last thing the frame does.

The call takes a plane count, an array of plane parameter blocks, and an
optional block of present parameters:

```
Present(planeCount, planeParameters, presentParameters)
planeParameters[i] = { token, resourceCount, resources[], sourceRect?, destPlacementBase? }
presentParameters  = { immediateThresholdPercent, ... }
```

Named fields confirmed in public sources: the frame pipeline token, the
resource count and the resource array in each plane block, the destination
placement base scale used when streaming resolution changes, and the immediate
threshold percentage in the present block. A source rectangle per plane is
reported by prior art, not by Microsoft's samples.

Behaviour worth noting because it changes how the runner schedules work:

- The present call is not tied to the graphics queue. A public sample presents
  from the compute queue while the graphics queue holds the render work. The
  runner must therefore accept a present on any queue it handed out, and the
  copy it performs must be ordered after that queue's submissions.
- A present with a plane count of zero is a release call: public sample code
  uses it at teardown, before it releases the resources that were presented.
  Treat it as "drop the queued planes", and do not treat it as an error.
- The token ties the frame to a frame event the title waited on, so the
  runtime can attribute presentation statistics to the right frame. The runner
  can ignore the token for correctness and still use it for correlation in its
  own logs.

**Evidence: B** for the call shape and the queue-independence (public sample
code, which also passes plane count zero), **C** for the source rectangle and
for any meaning attached to the extra present parameters beyond the threshold
described publicly.

### 6.2 The resource contract

Display-plane resources are not ordinary textures, and public sample code
shows the two pieces of the contract:

- They are created in a heap flagged for display use.
- They live in the present state, and every frame transitions them out to a
  render or unordered-access state for rendering and back to the present state
  before the present call.

PC D3D12 has neither of those: no display heap flag, and no swap chain
backbuffer that a title transitions to and from on its own schedule. The
runner therefore owns a translation: the console resource is an ordinary
committed resource on the PC side, and its "present" state is only
bookkeeping, because the copy out of it is a normal D3D12 copy that respects
the barriers the title recorded.

### 6.3 Mapping a console present onto a PC swap chain

The PC only puts pixels on screen through DXGI. The runner keeps its own swap
chain, created with the flip model, and turns each console present into work
and a present:

```
on Present(planes, presentParams):
    if planes is empty:
        record that nothing is queued; return success
    plane = planes[0]
    if plane.resourceCount == 0: return success
    src = resolve(plane.resources[last])         # the resource to show
    dst = swapChain.currentBackBuffer
    validate src.state == presentState           # per 6.2, our bookkeeping
    queue = the queue the call arrived on
    if formats match and size matches and no source rect:
        queue.submit(CopyResource(dst, src))     # one blit, no shader
    else:
        queue.submit(CopyTextureRegion(dst, plane.sourceRect, src, ...))
    queue.submit(signal our own present fence)
    wait on that fence on the CPU, bounded
    swapChain.Present(syncInterval)
```

Points that matter, and that the report can defend:

1. The copy is plain D3D12. No vendor extension, no format that only one GPU
   family has, no assumption about memory type. It works on WARP, on a
   discrete GPU and on an integrated one.
2. `CopyResource` requires identical formats and identical dimensions. A title
   that renders at a resolution the window does not match, or in a format the
   swap chain cannot hold, needs `CopyTextureRegion` with a source rectangle,
   or a conversion pass. Both are ordinary D3D12.
3. The present must be ordered after the queue's submissions, which means the
   copy rides on that queue or on a queue that waits on it. Presenting from a
   second queue without that wait would show a frame that is not finished.
4. The swap chain is the runner's, not the title's. The title has no handle to
   it and never sees a window; window creation, resize and fullscreen belong
   to the runner.
5. Present timing is the runner's approximation of scanout. DXGI presents at a
   sync interval; the console's tearing threshold and frame events have no PC
   equivalent. The runner should present at the interval that matches the
   display and pace the title with its own frame clock (section 6.4), not try
   to emulate the threshold.

**Evidence: B** for the contract (public samples create and transition the
resources this way), **C** for the copy strategy, which is a design choice from
prior art and has not been measured in the runner.

### 6.4 The frame clock that surrounds the present

A title that presents through the console path is usually paced by console
frame events, not by a waiting present:

- It sets a frame interval and a period, and registers a frame event.
- Each frame it waits for the event and receives a frame pipeline token.
- It may then query presentation statistics for that token: when the frame
  started, when it was rendered, when it was presented, and what fraction of
  the scan had been shown (the statistic that says a frame tore).
- The present call carries the same token.

The runner has no scanout, so its frame clock is its own: a timer at the
requested interval, handing out tokens, with a wait that returns promptly. The
statistics calls then answer from the runner's own timeline or report "not
available yet", which public sample code already handles for the real console.
What the runner must not do is answer a frame event wait with a value the
present path never sees, or a title that correlates by token will stall.

**Evidence: B** for the sequence (public sample code plus the public note
that `PresentX` is where a streaming title's placement scales apply), **C** for
the substitute clock's exact behaviour.

### 6.5 What will break on the runner, and how it should look

| Symptom | Likely cause | What to log |
|---|---|---|
| Frame loop runs, window never changes | present was classified but stubbed | plane count, resource count, one resource pointer per call |
| Window shows a stale frame | copy not ordered after the queue, or copy of the wrong plane | queue identity, our present fence value, token |
| Black screen with a working loop | plane 0 not the scene, or format mismatch | format of source and destination, dimensions, source rect |
| Title stalls after some frames | a signal dropped, or a wait answered wrongly | fence identity, wait value, completed value at the moment of the wait |
| Torn or half-drawn frame | copy issued before the render finished | submission order per queue, barrier state of the source |

## 7. Console queue compared with the PC queue

| | Console | PC |
|---|---|---|
| Created by | GDK device, with a console parameter block reserving ring and scratch memory; creator ID available on Series | `ID3D12Device::CreateCommandQueue`, no ring sizing |
| Interface | documented prefix plus console methods (present, submission variant, signal variant, further console-only entries) | documented interface only |
| Present | a call on the queue, taking display planes | `IDXGISwapChain::Present`, taking no resource |
| Display resources | title-owned, display heap, present state | swap chain backbuffers, owned by DXGI |
| Pacing | frame events and intervals set on the device | none; the app decides |
| Signal | documented signal, plus a variant with a flush word | documented signal only |
| Synchronisation | the same fence model | the same fence model |
| Memory | unified; a resource can be addressed by both processors | shared or dedicated; residency is the app's problem |

The synchronisation row is the important one: fences behave the same, so the
signal and wait mapping is the least risky part of the queue work. The present
row is the most risky, because nothing on the console path maps one to one.

**Evidence: B** for every row that public documentation or public samples
carry; the console-only entries are reported by prior art and are marked as
such in section 3.3.

## 8. What the runner needs, stated as roles

Nothing below names a position, because positions are game data:

1. A queue object that answers the documented interface by forwarding, and
   refuses every console entry it has not been taught, with a log line.
2. A submission entry point: documented call first, console variant forwarded
   to it, extra words logged.
3. A signal and a wait that preserve fence identity and values, with the flush
   word logged and ignored.
4. A present entry point that copies the scene plane into the runner's flip
   model swap chain on the queue that presented, and presents at a fixed
   interval.
5. A frame clock that hands out tokens and answers frame statistics from the
   runner's own timeline.
6. A log that ties a frame number to a present and to the token, so a wrong
   image can be traced to a frame without ever printing a resource address.

## 9. Open questions

- Whether the title presents one plane or several. Public prior art reports
  two-plane titles (scene plus a larger overlay), which decides whether the
  copy path needs a compositor. Nothing in this study measures the title.
- Whether console formats the title renders into can be held by the runner's
  swap chain without conversion. This decides whether the copy is a
  `CopyResource` or a full screen pass.
- Whether the submission variant's extra words are ever non-zero on this
  title. One log answers it.
- Whether the signal variant's flush word has any observable effect when the
  runner maps it to the documented signal. Prior art says no, and this study
  did not test it.
- How the title reacts to a frame event wait that returns a token before any
  present has happened. Public sample code tolerates it; a title under
  test may not.

## 10. Sources

Microsoft documentation, public:

- [ID3D12CommandQueue](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nn-d3d12-id3d12commandqueue)
- [ID3D12CommandQueue::ExecuteCommandLists](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-executecommandlists)
- [ID3D12CommandQueue::Signal](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-signal)
- [ID3D12CommandQueue::Wait](https://learn.microsoft.com/en-us/windows/win32/api/d3d12/nf-d3d12-id3d12commandqueue-wait)
- [IDXGISwapChain::Present](https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgiswapchain-present)
- [XBOX `CreateCommandQueue`](https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12device/methods/id3d12device_createcommandqueue_public)
- [XBOX `ID3D12CommandQueue::Signal`](https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12commandqueue/methods/id3d12commandqueue_signal_public)
- [XBOX `ID3D12CommandQueue::Wait`](https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12commandqueue/methods/id3d12commandqueue_wait_public)
- [XBOX `ID3D12Device9::CreateCommandQueue1`](https://docs.xbox.com/reference/graphics/d3d12/interfaces/id3d12device9/methods/id3d12device9_createcommandqueue1_public)
- [XBOX `XGameStreamingSetResolution`](https://docs.xbox.com/reference/system/xgamestreaming/functions/xgamestreamingsetresolution),
  the official text that names `ID3D12CommandQueue::PresentX` and its
  destination placement scale
- [Direct3D 12 programming guide](https://docs.xbox.com/build/gdk-and-engines/guides/directx-12-programming-guide)

Microsoft sample code, public repository, read for call shapes only:

- [`Xbox-GDK-Samples`, FramePacing sample](https://github.com/microsoft/Xbox-GDK-Samples/tree/main/Samples/Graphics/FramePacing),
  which presents from the compute queue, creates display resources, drives the
  frame events and reads frame statistics
- [SDL, `SDL_render_d3d12_xbox.cpp`](https://github.com/libsdl-org/SDL/blob/main/src/render/direct3d12/SDL_render_d3d12_xbox.cpp),
  a minimal console present path with one plane

Third-party translation layers, public: their reported method-table layouts
informed section 3. No code, table or value from them is reproduced here, and
anything they are the only support for is marked C.

## 11. Evidence summary

| Conclusion | Level |
|---|---|
| The console queue is a COM object with the documented prefix plus console methods | B |
| The mapping method (proxy table, argument shape, substitution) identifies the queue roles without game data | B |
| `ExecuteCommandLists` semantics as documented apply to the console submission | B |
| A console submission variant exists with extra words after count and array | C |
| Signal and Wait map one to one to the PC fence model | B |
| A console signal variant carries a flush word | C |
| `PresentX` takes a plane count, plane parameter blocks and optional present parameters | B |
| Present may be issued on any queue the title holds | B |
| Present with zero planes queues nothing and is a release call | C |
| Display resources are created for display use and live in the present state | B |
| Copying plane 0 into a flip model swap chain is a valid PC mapping | C |
| Sourcing frames from the runner's own clock can stand in for frame events | C |
| What this title actually calls: planes used, submission path, extra words | C (not measured) |

**Level for the study as a whole: B.** The behaviour of the queue and the
present call is established by public documentation and public sample code
that agree with each other. Everything specific to this title, every console
variant beyond a forwarded call, and the copy strategy itself are C: noted,
plausibly consistent, not yet measured in the runner. The next step is a run
that logs plane count, queue identity and token per present, which moves
exactly those C rows.
