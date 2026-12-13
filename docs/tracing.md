# Tracing a problem: `MULLION_TRACE_<CATEGORY>`

Each category of a problem has its own variable. `1` logs only what is out of the ordinary in it, at little cost, and
turns on nothing that costs the GPU. `heavy` logs every event of the category and turns on its slow modes. Turn on only
the categories the problem needs: heavy modes slow a game noticeably and write large logs.

```bash
MULLION_TRACE_GPU=1 MULLION_TRACE_RESOURCE=1 wine game.exe
```

| Variable | Use it for | `1` logs | `heavy` adds |
|---|---|---|---|
| `MULLION_TRACE_GPU` | device removal, GPU hangs, GPU errors | every command buffer that fails, on every queue (Metal reports the first of a GPU fault, and those after it as innocent victims), device removal, and a command buffer that has not completed after 2 s (`MULLION_TRACE_GPU_HANG_MS`) | each failed command buffer's passes and what became of each, and the most its indirect commands asked for (`MULLION_D3D12_GPU_ERRORS`; the GPU records them as it runs); every command buffer's commit and completion |
| `MULLION_TRACE_SYNC` | hangs and deadlocks | a queue `Wait` that holds the queue's work back | every `Signal`, `Wait`, `ExecuteCommandLists` and fence completion |
| `MULLION_TRACE_RESOURCE` | resources made wrong, tiled resources | reserved resources, failed resource creation, `UpdateTileMappings` and `CopyTileMappings` with their regions and ranges, and what each queue has on the GPU when a tile mapping is made | every committed and placed resource; every range of a tile mapping; every D3D12 texture copy, texture SRV (with the Metal format it gets) and `GetResourceTiling` |
| `MULLION_TRACE_MEMORY` | out of memory, paging | heaps, and every 5 s the process's memory footprint and the system's swap and paging | every `QueryVideoMemoryInfo` |
| `MULLION_TRACE_SHADER` | stutter, shaders that fail | pipelines that take 20 ms or more to make, or are made after the first present, and each distinct sampler that makes shaders take a slower path (a custom border color, a minimum or maximum filter, or an anisotropic filter with a bias) | every pipeline and its time; the shaders, written to `shaders/` |
| `MULLION_TRACE_PRESENT` | frame pacing | a present 50 ms or more after the one before | every present |
| `MULLION_TRACE_PASS` | wrong render passes | | every Metal pass with its pipelines; D3D11 render passes with their size and draws (`MULLION_TRACE_ENCODERS`) |
| `MULLION_TRACE_API` | the call that fails | Mullion's info and debug lines | its trace lines |
| `MULLION_TRACE_CPU` | low frame rates | Mullion's profile records (`MULLION_DIAG=profile`), written next to the log | |

While any category is on, the log also has Mullion's warnings and errors, whatever `MULLION_LOG_LEVEL` is: a game's own
output often goes nowhere.

## Diagnosing a stalled D3D12 queue

By default a long command buffer produces a warning and a flight record after 10 seconds, or after the interval
selected by GPU tracing. To stop submitting new work during a debugging run, set
`MULLION_D3D12_GPU_TIMEOUT_MS=20000` before launch. The 20 seconds start when the completion thread starts waiting
on the committed buffer. Time behind a pending application fence is excluded. The timeout and warning use the same
start time. If the timeout comes first, the timeout report replaces the warning.

If Metal still reports that buffer as committed or scheduled, Mullion removes the D3D12 device with
`DXGI_ERROR_DEVICE_HUNG`. This can end a game even for valid, slow work. The queue retains in-flight resources
until real completion. Device removal cannot cancel work already submitted to Metal or reset a stalled driver.
Unset the variable or set it to `0` to restore warning-only behavior. Invalid values and queues created with
`D3D12_COMMAND_QUEUE_FLAG_DISABLE_GPU_TIMEOUT` also leave the timeout disabled.

## Where the log goes

`~/Library/Logs/Mullion/<executable>/mullion.log`, or `mullion.log` in the folder `MULLION_TRACE_DIR` names (a macOS
path). Each line starts with the milliseconds since the log was opened, then the category and the Windows thread.
Each launch keeps the previous launch's log as `mullion.prev.log`. Lines reach the disk within a second; a GPU line, a
warning or an error at once, so a process that hangs or is ended right after still has them.

`router.log` in the same folder is the router's own record: one line a Direct3D generation the process asked for,
what answered it and which input decided -- this build's rule, the configuration, or the environment (see
[the router's section](../mullion.conf) in `mullion.conf`). `MULLION_TRACE_API=1` writes it, and
`MULLION_ROUTER_RECORD=1` writes it on its own. `tools/mullion-diag router <folder>` prints it back with the refusals
counted.

The flight recorder (`<executable>.flight` in the same `~/Library/Logs/Mullion`) is separate and always on: it keeps a
process's last events in memory and writes them on a crash, a removed device or a stuck command buffer.
