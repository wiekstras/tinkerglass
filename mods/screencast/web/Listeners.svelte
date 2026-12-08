<script lang="ts">
  // The network listener settings, each saved once it passes portError: the bridge uses the default for anything else.
  import { app } from "#web/app.svelte.ts";
  import manifest from "../mod.json" with { type: "json" };
  import { portError } from "./settings.ts";

  type Port = "port" | "discovery_port";
  const c = manifest.config;
  let stored = $state<Record<string, string>>({});
  /** text being typed, or left refused */
  let typed = $state<Partial<Record<Port, string>>>({});
  const locked = $derived(!app.g || (!!app.busy && !app.finalCheck));

  // only the latest read of the current connection counts
  let reads = 0;
  $effect(() => {
    const g = app.g;
    void app.configTick;
    if (!g) return;
    const read = ++reads;
    g.getConfig("screencast").then((v) => { if (read === reads && app.g === g) stored = v; }, () => {});
  });

  const value = (k: Port) => typed[k] ?? stored[k] ?? c[k].default;
  const discovery = $derived((stored.discovery ?? (c.discovery.default ? "1" : "0")) !== "0");

  async function save(k: string, v: string) {
    await app.setConfig("screencast", { [k]: v });
    if (app.error) return;
    // a read begun before this save may still answer, with the value from before it: it is dropped, the saved value
    // shown, and the whole config read again (the other settings may not have been read yet)
    stored = { ...stored, [k]: v };
    const g = app.g;
    const read = ++reads;
    g?.getConfig("screencast").then((all) => { if (read === reads && app.g === g) stored = all; }, () => {});
  }
  function left(k: Port, v: string) {
    typed[k] = v;
    if (portError(v)) return;
    void save(k, v).then(() => { if (typed[k] === v) delete typed[k]; });
  }
</script>

<div class="stack tight listeners">
  {#each [["port", c.port], ["discovery_port", c.discovery_port]] as const as [k, f] (k)}
    {@const error = typed[k] !== undefined ? portError(typed[k]!) : null}
    <label class="small">{f.label}
      <input id="screencast-{k}" type="text" inputmode="numeric" value={value(k)} disabled={locked} aria-invalid={!!error}
        oninput={(e) => { typed[k] = e.currentTarget.value; }} onchange={(e) => left(k, e.currentTarget.value)} />
      {#if error}<span class="err">Not saved: {error}.</span>{:else}<span class="muted">{f.help}</span>{/if}
    </label>
  {/each}
  <label class="small check"><input type="checkbox" checked={discovery} disabled={locked}
    onchange={(e) => {
      const box = e.currentTarget;
      // a refused write leaves `stored` as it was, and Svelte does not reassign an unchanged `checked`
      void save("discovery", box.checked ? "1" : "0").then(() => { box.checked = discovery; });
    }} /> {c.discovery.label}</label>
  <span class="small muted">{c.discovery.help}</span>
</div>

<style>
  .listeners label { display: flex; flex-direction: column; gap: 4px; }
  .listeners label.check { flex-direction: row; align-items: center; }
  .err { color: var(--bad); }
</style>
