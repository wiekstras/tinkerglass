<script module lang="ts">
  /** The settings this panel shows itself; the mod card's form leaves them out. */
  export const handles = ["picture"];
</script>

<script lang="ts">
  // Background panel: one tile per background, the chosen one marked; a click chooses it and the
  // goggles show it at once. The presets show their real pictures (the shipped JPEGs, bundled in
  // the site); "Custom" shows your uploaded picture, or asks for one: a picked picture is
  // converted to a 1920×1080 JPEG in the browser, uploaded and chosen. DJI's tile shows the stock
  // picture read from the goggles.
  import { app } from "#web/app.svelte.ts";
  import { dataPath } from "#core/goggles.ts";
  import type { Manifest } from "#core/manifest.ts";
  import { toScreenJpeg } from "./image.ts";

  const MINE = "My picture", STOCK = "DJI picture";
  const FILE = "background_disconnect.jpg";
  const STOCK_PATH = "/system/etc/extern_bitmap/background_disconnect.jpg";

  // the presets' pictures (assets/<name in lower case>.jpg, 60–170 KB each), by file name
  const pictures = import.meta.glob("../assets/*.jpg", { eager: true, query: "?url", import: "default" }) as Record<string, string>;
  const pictureOf = (name: string) => pictures[`../assets/${name.toLowerCase()}.jpg`];

  let { manifest }: { manifest: Manifest } = $props();

  let chosen = $state<string | null>(null);
  let mine = $state<string | null>(null);     // object URL of the uploaded picture, null: none
  let stock = $state<string | null>(null);    // object URL of DJI's picture
  let file = $state<File | null>(null);       // the picture picked in this visit (fill/fit redo it)
  let fit = $state<"cover" | "contain">("cover");
  let working = $state(false);
  let input: HTMLInputElement | undefined = $state();

  const presets = $derived((manifest.config?.picture.options ?? []).filter((o) => pictureOf(o)));
  const minePath = dataPath("background", FILE);
  // A live setting (this picture is one) can be written while an install's final check still runs:
  // the mods already run and the write touches no /vendor file. A click in that window used to be
  // ignored without a word (the tiles looked enabled), right after a fresh install.
  const locked = $derived(working || (!!app.busy && !app.finalCheck));

  const toUrl = (bytes: Uint8Array) => URL.createObjectURL(new Blob([bytes as BlobPart], { type: "image/jpeg" }));
  function setMine(url: string | null) { if (mine) URL.revokeObjectURL(mine); mine = url; }

  // the current choice; read again when the settings changed anywhere (the goggles' menu too)
  $effect(() => {
    const g = app.g;
    void app.configTick;
    void app.status;
    if (!g) return;
    g.getConfig("background").then((c) => { chosen = c.picture ?? String(manifest.config?.picture.default ?? ""); }, () => {});
  });

  // the uploaded picture and DJI's, read from the goggles once per connection
  $effect(() => {
    const g = app.g;
    if (!g) return;
    let live = true;
    const pull = async (path: string) => {
      const b = await g.readFile(path);
      return b?.length ? toUrl(b) : null;
    };
    pull(minePath).then((u) => { if (live) setMine(u); else if (u) URL.revokeObjectURL(u); }, () => {});
    pull(STOCK_PATH).then((u) => { if (live) stock = u; else if (u) URL.revokeObjectURL(u); }, () => {});
    return () => {
      live = false;
      setMine(null);
      if (stock) URL.revokeObjectURL(stock);
      stock = null;
    };
  });

  /** no way to the goggles: say so instead of ignoring the click */
  function notConnected() {
    app.error = "Not connected to the goggles: connect again (reload the page if that fails), then change the background.";
  }

  async function choose(name: string) {
    if (!app.g) { notConnected(); return; }
    if (chosen === name) return;
    await app.setConfig("background", { picture: name });
    if (!app.error) chosen = name;
  }

  // upload first, then choose it: the mod never sees "My picture" without the picture
  async function upload(f: File) {
    if (!app.g) { notConnected(); return; }
    working = true;
    try {
      const jpg = await toScreenJpeg(f, fit);
      await app.setData("background", FILE, jpg);
      if (app.error) return;
      setMine(toUrl(jpg));
      await choose(MINE);
    } catch (e) {
      app.error = e instanceof Error ? e.message : String(e);
    } finally { working = false; }
  }

  function picked(el: HTMLInputElement) {
    const f = el.files?.[0];
    el.value = "";
    if (!f) return;
    file = f;
    void upload(f);
  }

  function setFit(v: "cover" | "contain") {
    if (fit === v) return;
    fit = v;
    if (file) void upload(file);
  }

  function customClick() {
    if (mine) void choose(MINE);
    else input?.click();
  }

  async function remove() {
    if (!app.g) { notConnected(); return; }
    working = true;
    try {
      await app.removeData("background", FILE);
      setMine(null);
      file = null;
      if (chosen === MINE) await choose(String(manifest.config?.picture.default ?? presets[0]));
    } finally { working = false; }
  }
</script>

<div class="stack tight">
  <div class="tiles" role="radiogroup" aria-label="Background">
    {#each presets as name (name)}
      <button type="button" class="tile" class:on={chosen === name} role="radio" aria-checked={chosen === name}
        onclick={() => choose(name)} disabled={locked}>
        <img src={pictureOf(name)} alt="" loading="lazy" width="1920" height="1080" />
        <span class="small">{name}</span>
      </button>
    {/each}
    <button type="button" class="tile" class:on={chosen === MINE && !!mine} role="radio" aria-checked={chosen === MINE && !!mine}
      onclick={customClick} disabled={locked} title={mine ? "Your picture" : "Upload a picture of your own"}>
      {#if mine}
        <img src={mine} alt="" width="1920" height="1080" />
      {:else}
        <span class="empty" aria-hidden="true">{working ? "…" : "+"}</span>
      {/if}
      <span class="small">Custom</span>
    </button>
    <button type="button" class="tile" class:on={chosen === STOCK} role="radio" aria-checked={chosen === STOCK}
      onclick={() => choose(STOCK)} disabled={locked}>
      {#if stock}<img src={stock} alt="" width="1920" height="1080" />{:else}<span class="empty" aria-hidden="true"></span>{/if}
      <span class="small">DJI</span>
    </button>
  </div>
  <input bind:this={input} id="bg-file" type="file" accept="image/*" hidden onchange={(e) => picked(e.currentTarget)} />
  {#if mine}
    <div class="row small acts">
      <button class="link" onclick={() => input?.click()} disabled={locked}>Upload another picture</button>
      <button class="link" onclick={remove} disabled={locked}>Delete it</button>
      {#if file}
        <span class="fit" role="radiogroup" aria-label="Scaling">
          <label><input type="radio" name="bg-fit" checked={fit === "cover"} onchange={() => setFit("cover")} disabled={locked} /> fill</label>
          <label><input type="radio" name="bg-fit" checked={fit === "contain"} onchange={() => setFit("contain")} disabled={locked} /> fit</label>
        </span>
      {/if}
    </div>
  {/if}
  <p class="small muted">Shows on the goggles at once. Also chosen there: More → Tinkerglass → Settings → Background.</p>
</div>

<style>
  .tight { gap: 8px; }
  .tiles { display: grid; grid-template-columns: repeat(auto-fill, minmax(96px, 1fr)); gap: 8px; }
  .tile { display: grid; grid-template-columns: 100%; align-content: start; gap: 4px; padding: 4px; text-align: center; background: var(--surface-2); border: 2px solid transparent; border-radius: 10px; min-height: 0; }
  .tile.on { border-color: var(--accent); }
  .tile img, .empty { width: 100%; height: auto; aspect-ratio: 16 / 9; border-radius: 6px; object-fit: cover; }
  .empty { display: grid; place-items: center; border: 1px dashed var(--line-strong); color: var(--muted); font-size: 22px; box-sizing: border-box; }
  .acts { gap: 6px 14px; }
  .fit { display: inline-flex; gap: 10px; }
  /* locked by an operation (a disabled control must look disabled: a click that does nothing
     without a hint is what "the background could not be changed" looked like) */
  button:disabled, .link:disabled, .fit input:disabled { opacity: 0.45; cursor: not-allowed; }
</style>
