# Button sounds (`sounds`)

Choose how the goggles' buttons sound: More → Tinkerglass → Settings → Button sounds.

| Choice | Move | Select | Back |
|---|---|---|---|
| Original | stock | stock | stock |
| Soft click | short, quiet click | rounder click | a little lower |
| Chime | single soft note | two notes, rising | two notes, falling |
| Bubble | short glide up | glide up | glide down |
| Wood | quick knock | marimba-like knock that dies away | the same, lower |
| Tick | very quiet high tick | tick | lower tick |
| Off | silent | silent | silent |

Default: Wood at 50 % volume (the slider: 100 % = as designed, Original at 100 % is exactly stock). Each set also has its own "connected" chime. Warnings (low battery, overheating, weak signal,
…), recording and every other sound stay stock in every choice, including Off. A new choice
applies at once and plays once as a preview; no restart.

How it works: the mod interposes `buzzer_play` (libapp_util.so) in `dji_glasses` and plays its
note lists ([patterns.h](patterns.h)) through DJI's own `BuzzerManager::playBack`, so the
buzzer is driven exactly as the stock UI drives it. Details and the options considered:
[docs/architecture.md](../../docs/architecture.md#button-sounds).

Experimental until it has been checked on the goggles ([docs/safety.md](../../docs/safety.md)).
