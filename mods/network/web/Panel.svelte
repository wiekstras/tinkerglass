<script module lang="ts">
  import { FIELDS } from "./settings.ts";
  /** The settings this panel shows itself; the mod card's form leaves them out. */
  export const handles: string[] = [...FIELDS];
</script>

<script lang="ts">
  import { app } from "#web/app.svelte.ts";
  import Icon from "#web/components/Icon.svelte";
  import { AP_ADDRESS, BANDS, CHANNELS_5G, DEFAULTS, fromConfig, invalid, LIMITS, problems, pskState, toConfig, type Band, type Field, type Network } from "./settings.ts";

  let stored = $state<Record<string, string>>({});
  let draft = $state<Partial<Record<Field, string>>>({});
  let showPsk = $state(false);
  let showApPsk = $state(false);

  const saved = $derived(fromConfig(stored));
  const n = $derived(fromConfig({ ...stored, ...draft }));
  const changedKeys = $derived((Object.keys(draft) as Field[]).filter((f) => draft[f] !== String(saved[f])));
  const dirty = $derived(changedKeys.length > 0);
  const badKeys = $derived(changedKeys.filter((f) => invalid(f, draft[f]!)));
  const locked = $derived(!app.g || (!!app.busy && !app.finalCheck));
  const channels = Array.from({ length: LIMITS.channelMax - LIMITS.channelMin + 1 }, (_, i) => LIMITS.channelMin + i);
  const BAND_TEXT: Record<Band, string> = {
    auto: "Any channel",
    "5low": "5 GHz channels 36 to 48 (for flying a DJI O3)",
    "5": "5 GHz below 5.725 GHz",
    "24": "2.4 GHz only",
  };
  const refusals = $derived(problems(n));
  const apPsk = $derived(pskState(n.ap_psk));

  let reads = 0;
  $effect(() => {
    const g = app.g;
    void app.configTick;
    void app.status;
    if (!g) return;
    const read = ++reads;
    g.getConfig("network").then((c) => { if (read === reads && app.g === g) stored = c; }, () => {});
  });

  const val = (f: Field) => draft[f] ?? String(saved[f]);
  const set = (f: Field, v: string | number) => { draft[f] = String(v); };
  const error = (f: Field) => (draft[f] !== undefined && draft[f] !== String(saved[f]) ? invalid(f, draft[f]!) : null);

  async function apply() {
    const values = toConfig(Object.fromEntries(changedKeys.map((f) => [f, draft[f]!])) as Partial<Network>);
    await app.setConfig("network", values);
    if (app.error) return;
    stored = { ...stored, ...values };
    draft = {};
  }
  const discard = () => { draft = {}; };
</script>

<section class="stack net" aria-labelledby="network-settings">
  <h4 id="network-settings">Network</h4>
  <label class="small field mode">Mode
    <select id="network-mode" value={val("mode")} disabled={locked} onchange={(e) => set("mode", e.currentTarget.value)}>
      <option value="off">Off</option>
      <option value="ap">Hotspot: the goggles host a network</option>
      <option value="join">Join: the goggles join a network</option>
    </select>
  </label>

  <details class="box" open={n.mode === "join"}>
    <summary>Join a network{n.ssid ? `: ${n.ssid}` : ""}{n.mode === "join" ? " (in use)" : ""}</summary>
    <div class="grid">
      <label class="small field">Network name
        <input id="network-ssid" type="text" value={val("ssid")} disabled={locked} autocomplete="off" spellcheck="false"
          aria-invalid={!!error("ssid")} oninput={(e) => set("ssid", e.currentTarget.value)} />
        {#if error("ssid")}<span class="err">{error("ssid")}</span>{/if}
      </label>
      <div class="field small">
        <label for="network-psk">Network password</label>
        <div class="row nowrap">
          <input id="network-psk" type={showPsk ? "text" : "password"} value={val("psk")} disabled={locked} autocomplete="off" spellcheck="false"
            aria-invalid={!!error("psk")} oninput={(e) => set("psk", e.currentTarget.value)} />
          <button type="button" class="ghost" onclick={() => (showPsk = !showPsk)} aria-pressed={showPsk}>{showPsk ? "Hide" : "Show"}</button>
        </div>
        {#if error("psk")}<span class="err">{error("psk")}</span>{/if}
      </div>
    </div>
  </details>

  <details class="box" open={n.mode === "ap"}>
    <summary>Hotspot: {n.ap_ssid}{n.mode === "ap" ? " (in use)" : ""}</summary>
    {#if apPsk === "default"}
      <div class="note warn small" role="alert"><Icon name="alert" size={18} />
        <strong>Public default password <code>{DEFAULTS.ap_psk}</code>: set your own.</strong></div>
    {:else if apPsk === "open"}
      <div class="note warn small" role="alert"><Icon name="alert" size={18} /><strong>No password: anyone in range can join.</strong></div>
    {/if}
    <div class="grid">
      <label class="small field">Hotspot name
        <input id="network-ap-ssid" type="text" value={val("ap_ssid")} disabled={locked} autocomplete="off" spellcheck="false"
          aria-invalid={!!error("ap_ssid")} oninput={(e) => set("ap_ssid", e.currentTarget.value)} />
        {#if error("ap_ssid")}<span class="err">{error("ap_ssid")}</span>{/if}
      </label>
      <div class="field small">
        <label for="network-ap-psk">Hotspot password</label>
        <div class="row nowrap">
          <input id="network-ap-psk" type={showApPsk ? "text" : "password"} value={val("ap_psk")} disabled={locked} autocomplete="off" spellcheck="false"
            aria-invalid={!!error("ap_psk")} oninput={(e) => set("ap_psk", e.currentTarget.value)} />
          <button type="button" class="ghost" onclick={() => (showApPsk = !showApPsk)} aria-pressed={showApPsk}>{showApPsk ? "Hide" : "Show"}</button>
        </div>
        {#if error("ap_psk")}<span class="err">{error("ap_psk")}</span>{/if}
      </div>
      <label class="small field">5 GHz channel
        <select id="network-channel-5g" value={val("channel_5g")} disabled={locked} onchange={(e) => set("channel_5g", e.currentTarget.value)}>
          {#each CHANNELS_5G as c (c)}<option value={c}>{c === "off" ? "Off: 2.4 GHz" : `${c} (5 GHz)`}</option>{/each}
        </select>
        {#if refusals.channel_5g}<span class="err">Will not start: channel {n.channel_5g} {refusals.channel_5g}.</span>{/if}
      </label>
      {#if n.channel_5g === "off"}
        <label class="small field">Channel (2.4 GHz)
          <select id="network-channel" value={val("channel")} disabled={locked} onchange={(e) => set("channel", e.currentTarget.value)}>
            {#each channels as c (c)}<option value={String(c)}>{c}</option>{/each}
          </select>
          {#if refusals.channel}<span class="err">Will not start: channel {n.channel} {refusals.channel}.</span>{/if}
        </label>
      {:else}
        <label class="small field">Country
          <input id="network-country" type="text" maxlength="2" value={val("country")} disabled={locked} autocomplete="off" spellcheck="false"
            aria-invalid={!!error("country")} oninput={(e) => set("country", e.currentTarget.value)} />
          {#if error("country")}<span class="err">{error("country")}</span>
          {:else if refusals.country}<span class="err">A 5 GHz hotspot needs your country (US, DE, JP).</span>{/if}
        </label>
      {/if}
      <span class="small muted">Address on the hotspot: <span class="mono">{AP_ADDRESS}</span></span>
    </div>
  </details>

  <label class="small field mode">Band
    <select id="network-band" value={val("band")} disabled={locked} onchange={(e) => set("band", e.currentTarget.value)}>
      {#each BANDS as b (b)}<option value={b}>{BAND_TEXT[b]}</option>{/each}
    </select>
  </label>

  {#if dirty}
    <div class="save-bar">
      <span class="small">{badKeys.length ? "Fix the marked fields first." : "Not applied yet. A link that is up restarts with the new settings."}</span>
      <div class="row">
        <button type="button" class="ghost" onclick={discard} disabled={!!app.busy}>Discard</button>
        <button type="button" class="primary" onclick={apply} disabled={!!app.busy || locked || badKeys.length > 0}>Apply</button>
      </div>
    </div>
  {/if}
</section>

<style>
  .net { gap: 12px; min-width: 0; }
  .mode { max-width: 460px; }
  select { width: 100%; min-width: 0; }
  h4 { font-size: 15px; margin: 0; }
  .box { border: 1px solid var(--line); border-radius: 12px; padding: 10px 14px; max-width: 720px; }
  .box summary { cursor: pointer; font-weight: 600; }
  .box[open] summary { margin-bottom: 10px; }
  .grid { display: grid; gap: 12px; grid-template-columns: repeat(auto-fit, minmax(min(220px, 100%), 1fr)); }
  .field { display: grid; gap: 5px; font-weight: 560; align-content: start; min-width: 0; }
  .field > span { font-weight: 400; }
  .nowrap { flex-wrap: nowrap; gap: 6px; min-width: 0; }
  .nowrap input { flex: 1; min-width: 0; }
  input[aria-invalid="true"] { border-color: var(--bad); }
  .err { color: var(--bad); }
  .save-bar { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: 10px 14px; max-width: 720px;
    padding: 10px 14px; border-radius: 12px; border: 1px solid color-mix(in srgb, var(--warn) 40%, var(--line)); }
</style>
