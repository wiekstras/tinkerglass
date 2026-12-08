<script lang="ts">
  import { untrack, type Component } from "svelte";
  import { app } from "#web/app.svelte.ts";
  import { needsReload, parseConfig, type Manifest } from "#core/manifest.ts";
  import Icon, { type IconName } from "./Icon.svelte";

  let { id, version, manifest, ondirty }: { id: string; version: string; manifest?: Manifest; ondirty?: (dirty: boolean) => void } = $props();

  // first-party panels: mods/<id>/web/Panel.svelte, compiled into the site; a panel's
  // `handles` lists the settings it shows itself, which the form below leaves out
  type PanelModule = { default: Component<{ manifest: Manifest }>; handles?: string[] };
  const panels = import.meta.glob("../../../../../mods/*/web/Panel.svelte") as Record<string, () => Promise<PanelModule>>;
  const panelKey = $derived(Object.keys(panels).find((k) => k.includes(`/mods/${id}/web/`)));
  let panel = $state<PanelModule | null>(null);
  $effect(() => {
    const key = panelKey;
    panel = null;
    if (key) panels[key]().then((m) => { if (panelKey === key) panel = m; });
  });
  // with a panel, its settings show once it has loaded (no flash of a field it replaces)
  const fields = $derived(
    !manifest?.config || (panelKey && !panel) ? [] : Object.entries(manifest.config).filter(([k]) => !panel?.handles?.includes(k)),
  );

  type Value = boolean | string | number;
  let values = $state<Record<string, Value>>({});
  let savedValues = $state<Record<string, Value>>({});
  let changed = $state<string[]>([]);   // keys edited since the last load or save
  const dirty = $derived(changed.length > 0);
  $effect(() => {
    const d = dirty;
    untrack(() => ondirty?.(d));
  });
  const reload = $derived(!!manifest && needsReload(manifest, changed));
  const hasConfig = $derived(!!manifest?.config && Object.keys(manifest.config).length > 0);
  const hasManual = $derived(fields.some(([, f]) => !f.live));
  const hasData = $derived(!!manifest?.data && Object.keys(manifest.data).length > 0);
  const saveMode = $derived<"dirty" | "manual" | "auto" | "session">(
    dirty ? "dirty" : hasManual ? "manual" : hasConfig || hasData ? "auto" : "session",
  );
  // a save of this mod just finished: the pill says "Saved" in place for a moment (no extra row)
  const justSaved = $derived(app.savedFor === id);
  const iconName = $derived<IconName>(id === "pcdisplay" ? "monitor" : id === "background" ? "image" : id === "sounds" ? "bolt" : "puzzle");

  // as the goggles store them (they check each value against the installed schema)
  const stored = (v: Value) => (typeof v === "boolean" ? (v ? "1" : "0") : String(v));
  const only = (keys: string[]) => Object.fromEntries(keys.map((k) => [k, stored(values[k])]));
  // a live setting (the mod picks it up by itself) is saved at once, on its own; the others wait
  // for Save. Each save sends only its keys: the goggles merge them with the rest.
  const edit = (key: string, v: Value, commit = true) => {
    values[key] = v;
    if (manifest?.config?.[key]?.live) {
      if (!commit) return;
      changed = changed.filter((k) => k !== key);
      void app.setConfig(id, only([key]));
    } else if (!changed.includes(key)) changed = [...changed, key];
  };
  const save = () => {
    const keys = changed;
    changed = [];
    void app.setConfig(id, only(keys)).then(() => { if (!app.error) savedValues = { ...values }; });
  };
  const discard = () => {
    values = { ...savedValues };
    changed = [];
  };

  // read again when the settings changed anywhere (an event over the link) or after a refresh
  $effect(() => {
    const g = app.g;
    void app.configTick;
    void app.status;
    if (!manifest?.config || !g) return;
    g.getConfig(id).then((c) => {
      const fresh = parseConfig(manifest!, Object.entries(c).map(([k, v]) => `${k}=${v}`).join("\n"));
      savedValues = { ...fresh };
      for (const k of changed) fresh[k] = values[k];       // keep what is being edited
      values = fresh;
    }, () => {});
  });

  async function upload(slot: { file: string; max_kb: number }, input: HTMLInputElement) {
    const f = input.files?.[0];
    if (!f) return;
    if (f.size > slot.max_kb * 1024) { app.error = `${f.name} is larger than ${slot.max_kb} KB`; return; }
    await app.setData(id, slot.file, new Uint8Array(await f.arrayBuffer()));
    input.value = "";
  }
</script>

<article class="card mod">
  <header class="mod-head">
    <div class="mod-title-row">
      <span class="mod-badge"><Icon name={iconName} size={22} /></span>
      <div class="stack tight">
        <div class="row title-line">
          <h3>{manifest?.name ?? id}</h3>
          <span class="muted small">{version}</span>
        </div>
        {#if manifest}<p class="muted">{manifest.summary}</p>{/if}
      </div>
    </div>
    <div class="save-pill">
      {#if saveMode === "dirty"}
        <span class="pill warn">Unsaved changes</span>
      {:else if justSaved}
        <span class="pill ok"><Icon name="check" size={14} /> Saved</span>
      {:else if saveMode === "auto"}
        <span class="pill ok">Auto-saves</span>
      {:else if saveMode === "manual"}
        <span class="pill idle">Manual save</span>
      {:else}
        <span class="pill idle">Session only</span>
      {/if}
    </div>
  </header>

  {#if manifest?.links?.companions?.length}
    <p class="small">Works with: {#each manifest.links.companions as c, i (c.url)}{i ? ", " : ""}<a href={c.url}>{c.label}</a>{/each}</p>
  {/if}

  {#if panel && manifest}
    <panel.default {manifest} />
  {/if}

  {#if manifest && fields.length}
    <form class="stack fields" onsubmit={(e) => { e.preventDefault(); save(); }}>
      {#each fields as [key, f] (key)}
        <div class="field">
          {#if f.type === "bool"}
            <label class="check"><input type="checkbox" id="{id}-{key}" checked={!!values[key]} onchange={(e) => edit(key, e.currentTarget.checked)} /> {f.label}</label>
          {:else if f.type === "enum"}
            <label class="small">{f.label}
              <select id="{id}-{key}" value={String(values[key] ?? f.default)} onchange={(e) => edit(key, e.currentTarget.value)}>
                {#each f.options ?? [] as o (o)}<option>{o}</option>{/each}
              </select></label>
          {:else if f.type === "int"}
            <label class="small">{f.label} <span class="muted">{values[key] ?? f.default}{f.unit ?? ""}</span>
              <input id="{id}-{key}" type="range" min={f.min ?? 0} max={f.max ?? 100} step={f.step ?? 1}
                value={Number(values[key] ?? f.default)} oninput={(e) => edit(key, Number(e.currentTarget.value), false)}
                onchange={(e) => edit(key, Number(e.currentTarget.value))} /></label>
          {:else}
            <label class="small">{f.label}
              <input id="{id}-{key}" type={f.secret ? "password" : "text"} value={String(values[key] ?? f.default)} oninput={(e) => edit(key, e.currentTarget.value, false)}
                onchange={(e) => edit(key, e.currentTarget.value)} /></label>
          {/if}
          {#if f.help}<span class="small muted">{f.help}</span>{/if}
        </div>
      {/each}

      {#if dirty}
        <div class="save-bar dirty">
          <span class="small">You have unsaved changes.{reload ? " Saving restarts the mods." : ""}</span>
          <div class="row">
            <button type="button" class="ghost" onclick={discard} disabled={!!app.busy}>Discard</button>
            <button class="primary" disabled={!!app.busy}>{reload ? "Save and restart mods" : "Save"}</button>
          </div>
        </div>
      {/if}
    </form>
  {/if}

  {#if manifest?.data && !panelKey}
    <div class="stack tight">
      {#each Object.entries(manifest.data) as [key, slot] (key)}
        <label class="small">{slot.label}
          <input id="{id}-data-{key}" type="file" accept={slot.accept} onchange={(e) => upload(slot, e.currentTarget)} /></label>
      {/each}
    </div>
  {/if}

  {#if saveMode === "auto" || (saveMode === "manual" && !dirty)}
    <p class="small muted save-hint">
      {#if saveMode === "auto"}
        Changes apply and save to the goggles immediately.
      {:else}
        Changes are saved only when you click Save.
      {/if}
    </p>
  {/if}

  {#if manifest}
    <details class="small details-box">
      <summary>Details</summary>
      <div class="stack tight details-body">
        {#if manifest.description}<p>{manifest.description}</p>{/if}
        {#if manifest.capabilities?.length}<p>Does: {manifest.capabilities.join(" · ")}</p>{/if}
        {#if manifest.firmware}<p>Tested on firmware {manifest.firmware.join(", ")}</p>{/if}
        {#if manifest.links?.source}<p><a href={manifest.links.source}>Source code</a></p>{/if}
      </div>
    </details>
  {/if}
</article>

<style>
  /* a mod's card wears the accent gradient along its top edge */
  .mod { position: relative; overflow: hidden; padding: 24px; gap: 16px; }
  .mod::before { content: ""; position: absolute; inset: 0 0 auto; height: 3px; background: var(--grad); }
  .mod-head { display: flex; flex-wrap: wrap; justify-content: space-between; align-items: flex-start; gap: 12px 16px;
    padding-bottom: 14px; border-bottom: 1px solid var(--line); }
  .mod-title-row { display: flex; gap: 12px; align-items: flex-start; min-width: 0; flex: 1 1 280px; }
  .mod-badge { display: inline-grid; place-items: center; width: 40px; height: 40px; border-radius: 10px; flex: none;
    background: var(--accent-soft); color: var(--accent); }
  .title-line { gap: 8px; align-items: baseline; }
  h3 { font-size: 18px; }
  h3 + .muted { font-weight: 500; }
  .tight { gap: 5px; }
  /* the save state swaps text in place: the pill keeps its width, so nothing moves */
  .save-pill { display: flex; justify-content: flex-end; }
  .save-pill .pill { min-width: 8em; justify-content: center; }
  .fields { gap: 14px; }
  .field { display: grid; gap: 4px; max-width: 460px; }
  label.small { display: grid; gap: 5px; font-weight: 560; }
  .save-bar { display: flex; flex-wrap: wrap; align-items: center; justify-content: space-between; gap: 10px 14px;
    padding: 12px 14px; border-radius: var(--r-sm); background: var(--warn-soft);
    border: 1px solid color-mix(in srgb, var(--warn) 30%, transparent); }
  .save-hint { display: inline-flex; align-items: center; gap: 6px; padding-top: 2px; }
  .details-box { border-top: 1px solid var(--line); padding-top: 12px; }
  .details-body { padding-top: 8px; }
</style>
