/*
 * The PS4 encrypted-save panel.
 *
 * A PS4 save exported with the system menu's copy to USB storage is not a
 * folder of files. It is two files per save, filed under
 * PS4/SAVEDATA/<user>/<title ID>/:
 *
 *   SAVEDATA00         the save: a whole filesystem image, encrypted and
 *                      signed block by block
 *   SAVEDATA00.bin     the 96-byte sealed key that opens it
 *
 * The same pair taken off the console's hard drive calls the image
 * sdimg_SAVEDATA00. Both are recognised by content, not by name.
 *
 * The files a patch addresses are inside the image. This panel opens it, hands
 * any file out for the patcher above or an editor, takes edited ones back,
 * and gives back the image re-signed and re-encrypted. The sealed key is not
 * touched: it stays valid for the new image.
 *
 * What differs from the PSP and PS3 panels, and shows up all over this file:
 *
 *   the KEYS are the person's    Nothing opens without the PS4's own keys,
 *                                and none ship: the person brings a key file
 *                                (pkg_pfs_tool's config.ini format). It goes
 *                                straight to the worker and is not kept here
 *                                -- not in a variable, not in localStorage.
 *                                Reloading the page forgets it.
 *   a SESSION, not a call        The image stays open in the worker, so files
 *                                can be taken out and put back one after
 *                                another, and each put-back returns the whole
 *                                image with everything so far.
 *
 * All of the work happens in the worker, in the same wasm module the rest of
 * the page uses (core/ps4/, sdtool vendored). Nothing is uploaded.
 */
import { hasAccountId, settings } from './settings.js';

const $ = (id) => document.getElementById(id);

const escapeHtml = (s) => String(s).replace(/[&<>"']/g,
    (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));

let call = null;         /* the worker envelope, handed in by app.js */

/* ---- state -------------------------------------------------------------- */

let keys = null;         /* { name, count, what } -- never the keys themselves */
let image = null;        /* { name, bytes } -- SAVEDATA00 or sdimg_...        */
let sealed = null;       /* { name, bytes } -- ....bin                        */
let info = null;         /* what the open image holds, from the worker        */
let opened = false;      /* the worker holds image + sealed open right now    */
let rebuilt = null;      /* the latest image with every change put back       */
let changed = [];        /* paths put back in this session                    */
let putPath = '';        /* which file the "put back" picker is for           */

/* ---- recognising what was dropped -------------------------------------- */

const PFS_MAGIC = [0x0B, 0x2A, 0x33, 0x01, 0, 0, 0, 0];   /* at offset 8 */

function kindOf(name, bytes) {
    if (bytes.length === 0x60 &&
        String.fromCharCode(...bytes.subarray(0, 8)) === 'pfsSKKey')
        return 'sealed';
    if (bytes.length >= 0x8000 && PFS_MAGIC.every((b, i) => bytes[8 + i] === b))
        return 'image';
    /* A key file is text. Read only its head to decide -- it is the person's
     * keys, and nothing here needs more of it than that. */
    const head = new TextDecoder().decode(bytes.subarray(0, 4096));
    if (/sealed_key_|sd_content_key_/i.test(head) || /\.(ini|txt|conf)$/i.test(name))
        return 'keys';
    return '';
}

/* SAVEDATA00 <-> SAVEDATA00.bin, the pairing the USB export uses, and
 * sdimg_SAVEDATA00 <-> SAVEDATA00.bin for a copy off the hard drive. */
const stemOfImage = (name) => name.replace(/^sdimg_/, '');
const stemOfSealed = (name) => name.replace(/\.bin$/i, '');
const looksPaired = () =>
    !image || !sealed || stemOfImage(image.name) === stemOfSealed(sealed.name);

/* ---- rendering ---------------------------------------------------------- */

function setStatus(text, tone) {
    const el = $('ps4-status');
    el.textContent = text || '';
    el.className = `status${tone ? ' ' + tone : ''}`;
}

function setBusy(text) {
    $('ps4-busy').hidden = !text;
    if (text) $('ps4-busy-text').textContent = text;
}

function showLog(lines) {
    if (!lines?.length) return;
    const el = $('ps4-log');
    el.textContent = (el.textContent ? el.textContent + '\n' : '') + lines.join('\n');
    $('ps4-log-wrap').hidden = false;
}

const human = (n) => n < 1024 ? `${n} bytes`
    : n < 1048576 ? `${(n / 1024).toFixed(n < 10240 ? 1 : 0)} KB`
    : `${(n / 1048576).toFixed(1)} MB`;

function renderSlots() {
    const rows = [
        { label: 'Key file', file: keys,
          note: keys ? `${keys.count} keys — ${keys.what}` : '',
          want: 'your PS4 keys (pkg_pfs_tool config.ini / sdtool keys.ini)' },
        { label: 'Save image', file: image, want: 'SAVEDATA00 (or sdimg_SAVEDATA00)' },
        { label: 'Sealed key', file: sealed, want: 'SAVEDATA00.bin, 96 bytes' },
    ];
    const filled = rows.filter((r) => r.file).length;

    $('ps4-drop').hidden = filled === 3;
    $('ps4-slots').hidden = !filled;
    $('ps4-slots').innerHTML = rows.map((r, i) => `
      <li class="slot${r.file ? ' filled' : ''}">
        <span class="slot-target">${escapeHtml(r.label)}</span>
        <span class="slot-file">${r.file
            ? `<strong>${escapeHtml(r.file.name)}</strong> <span class="dim">${
                escapeHtml(r.note || human(r.file.bytes.length))}</span>`
            : `<span class="dim">${escapeHtml(r.want)}</span>`}</span>
        <button type="button" class="linkish ps4-pick" data-i="${i}">${r.file ? 'change' : 'choose'}</button>
      </li>`).join('');
}

function renderInfo() {
    const box = $('ps4-info');
    box.hidden = !info;
    if (!info) return;

    const mine = info.account && hasAccountId() &&
        info.account.toLowerCase() === settings().ps3AccountId.toLowerCase();
    box.innerHTML = `
      <dl class="psp-facts">
        ${info.title ? `<dt>Game</dt><dd>${escapeHtml(info.title)}${
            info.detail ? ` <span class="dim">· ${escapeHtml(info.detail)}</span>` : ''}</dd>` : ''}
        ${info.title_id ? `<dt>Title ID</dt><dd><code>${escapeHtml(info.title_id)}</code></dd>` : ''}
        <dt>Encryption</dt>
        <dd>content key version ${info.key_ver} <span class="dim">· sealed key revision ${
            info.revision} · ${Number(info.blocks).toLocaleString()} blocks of 32 KB</span></dd>
        ${info.account ? `<dt>Signed to</dt><dd><code>${escapeHtml(info.account)}</code>${
            mine ? ' <span class="good-text">· your account</span>'
                 : hasAccountId() ? ' <span class="dim">· another account</span>' : ''}</dd>` : ''}
        <dt>Writing back</dt>
        <dd>${info.need_write
            ? `<span class="bad-text">not possible</span> <span class="dim">— the key file has no ${
                escapeHtml(info.need_write)}</span>`
            : '<span class="good-text">possible</span> <span class="dim">— files can be put back</span>'}</dd>
      </dl>`;
}

function renderFiles() {
    const box = $('ps4-files');
    box.hidden = !info;
    if (!info) return;

    /* The game's files first, the console's metadata after: sce_sys/ is never
     * what a patch addresses, but param.sfo is worth being able to look at. */
    const files = [...info.files].sort((a, b) =>
        (a.path.startsWith('sce_sys/') - b.path.startsWith('sce_sys/')) ||
        a.path.localeCompare(b.path));
    const canWrite = !info.need_write;

    box.innerHTML = `
      <p class="psp-key-head"><span class="option-label">Files in the save</span></p>
      <table class="ps4-files">
        ${files.map((f) => `
        <tr class="${f.path.startsWith('sce_sys/') ? 'dim' : ''}">
          <td><code>${escapeHtml(f.path)}</code>${
              changed.includes(f.path) ? ' <span class="good-text">· replaced</span>' : ''}${
              f.compressed ? ' <span class="dim">· compressed</span>' : ''}</td>
          <td class="ps4-size">${escapeHtml(human(Number(f.size)))}</td>
          <td><button type="button" class="linkish ps4-get" data-path="${escapeHtml(f.path)}">decrypt</button></td>
          <td>${canWrite && !f.compressed
              ? `<button type="button" class="linkish ps4-put" data-path="${escapeHtml(f.path)}">put back&hellip;</button>`
              : ''}</td>
        </tr>`).join('')}
      </table>
      <p class="psp-key-why">
        <strong>decrypt</strong> downloads one file, ready for the patcher above,
        <a href="./tools.html">the per-game tools</a> or a hex editor.
        <strong>put back</strong> takes the edited file and rebuilds the save
        around it. Several can go back one after another; each rebuild carries
        all of them.
      </p>`;
}

function renderActions() {
    const buttons = [];
    if (hasAccountId())
        buttons.push({
            key: 'sign', label: 'Sign to your account',
            on: !!info && !info.need_write,
            hint: 'Write your PSN account into sce_sys/param.sfo inside the save, '
                + 'so the console treats it as yours.',
        });
    $('ps4-actions').hidden = !info || !buttons.length;
    $('ps4-actions').innerHTML = buttons.map((b) => `
      <button type="button" class="action" data-key="${b.key}"${b.on ? '' : ' disabled'}>
        <span class="action-label">${b.label}</span>
        <span class="action-hint">${b.hint}</span>
      </button>`).join('');
}

function renderOutput() {
    const box = $('ps4-outputs');
    box.hidden = !rebuilt;
    if (!rebuilt) return;
    box.innerHTML = `
      <div class="output">
        <span class="output-name">${escapeHtml(image.name)}</span>
        <span class="output-note">${rebuilt.length.toLocaleString()} bytes · re-signed and re-encrypted</span>
        <button type="button" class="linkish ps4-save">Save</button>
      </div>`;
}

function renderAll() {
    renderSlots();
    renderInfo();
    renderFiles();
    renderActions();
    renderOutput();
}

/* ---- loading ------------------------------------------------------------ */

async function takeKeys(name, bytes) {
    setBusy('Reading the key file…');
    /* Transferred, not copied: the only copy of the file's text leaves this
     * thread, and the worker zeroes it once parsed. */
    const res = await call('ps4Keys', { text: bytes.buffer }, [bytes.buffer]);
    setBusy(null);
    showLog(res.log);
    if (!res.ok) {
        setStatus(`That key file did not load: ${res.error}`, 'bad');
        return false;
    }
    /* A stand-in for the slot: the name and what it held, never the bytes. */
    keys = { name, count: res.count, what: res.what, bytes: { length: 0 } };
    return true;
}

async function openImage() {
    info = null;
    rebuilt = null;
    changed = [];
    if (opened) { await call('ps4Close'); opened = false; }
    if (!keys || !image || !sealed) return;

    setBusy('Opening the save…');
    const res = await call('ps4Open', {
        image: image.bytes.slice().buffer,
        sealed: sealed.bytes.slice().buffer,
    });
    setBusy(null);
    showLog(res.log);

    if (!res.ok) {
        setStatus(looksPaired()
            ? `The save would not open: ${res.error}`
            : `The save would not open: ${res.error}. The two files' names do not pair `
              + `(${image.name} goes with ${stemOfImage(image.name)}.bin) — is that the right sealed key?`,
            'bad');
        return;
    }
    opened = true;
    info = res;
    setStatus(info.need_write
        ? 'Opened. Files can be decrypted, but not put back with this key file.'
        : 'Opened. Decrypt a file, patch or edit it, and put it back.', info.need_write ? '' : 'good');
}

async function loadFiles(list, into) {
    const files = [...(list || [])];
    if (!files.length) return;

    setStatus('');
    let reopen = false;
    for (const f of files) {
        const bytes = new Uint8Array(await f.arrayBuffer());
        const kind = into !== undefined ? ['keys', 'image', 'sealed'][into] : kindOf(f.name, bytes);

        if (kind === 'keys') {
            if (await takeKeys(f.name, bytes)) reopen = true;
        } else if (kind === 'image') {
            image = { name: f.name, bytes };
            reopen = true;
        } else if (kind === 'sealed') {
            if (bytes.length !== 0x60) {
                setStatus(`${f.name} is not a sealed key — those are exactly 96 bytes.`, 'bad');
                continue;
            }
            sealed = { name: f.name, bytes };
            reopen = true;
        } else {
            setStatus(`${f.name} is not a key file, a save image or a sealed key.`, 'bad');
        }
        if (into !== undefined) break;
    }
    if (reopen) await openImage();
    renderAll();
}

/* ---- running ------------------------------------------------------------ */

function download(bytes, name) {
    const url = URL.createObjectURL(new Blob([bytes], { type: 'application/octet-stream' }));
    const a = document.createElement('a');
    a.href = url; a.download = name;
    document.body.appendChild(a); a.click(); a.remove();
    setTimeout(() => URL.revokeObjectURL(url), 10_000);
}

async function getFile(path) {
    setBusy(`Decrypting ${path}…`);
    const res = await call('ps4Read', { path });
    setBusy(null);
    showLog(res.log);
    if (!res.ok) { setStatus(res.error, 'bad'); return; }
    const f = res.files[0];
    download(f.bytes, f.name);
    setStatus(`${path} — ${f.bytes.length.toLocaleString()} bytes downloaded as ${f.name}.`, 'good');
}

/* After a put-back or a signing: the rebuilt image, and what is in it now. */
function took(res, what) {
    showLog(res.log);
    if (!res.ok) { setStatus(res.error || 'That did not work.', 'bad'); return; }
    rebuilt = res.files[0].bytes;
    info = res.info || info;
    renderAll();
    setStatus(`${what} Save the rebuilt image over ${image.name} — keep `
        + `${sealed.name} beside it as it is: the sealed key does not change.`, 'good');
}

async function putFile(path, file) {
    const bytes = new Uint8Array(await file.arrayBuffer());
    setBusy(`Putting ${path} back and rebuilding the save…`);
    const res = await call('ps4Replace', { path, data: bytes.buffer }, [bytes.buffer]);
    setBusy(null);
    if (res.ok && !changed.includes(path)) changed.push(path);
    took(res, `${path} is back in the save, which was re-signed and re-encrypted.`);
}

async function sign() {
    setBusy('Signing…');
    const res = await call('ps4Sign', { account: settings().ps3AccountId });
    setBusy(null);
    if (res.ok && !changed.includes('sce_sys/param.sfo')) changed.push('sce_sys/param.sfo');
    took(res, 'Signed to your account.');
}

/* ---- wiring ------------------------------------------------------------- */

let pickInto;

/* The account action exists only when Settings names one. */
export function ps4SettingsChanged() {
    if ($('ps4')?.open) { renderInfo(); renderActions(); }
}

export function initPs4(worker) {
    call = worker;
    if (!$('ps4-open')) return;

    $('ps4-open').addEventListener('click', () => {
        setStatus('');
        $('ps4-log-wrap').hidden = true;
        $('ps4-log').textContent = '';
        renderAll();
        $('ps4').showModal();
    });

    $('ps4-drop').addEventListener('click', (ev) => {
        if (ev.target === $('ps4-file')) return;
        pickInto = undefined;
        $('ps4-file').multiple = true;
        $('ps4-file').click();
    });
    $('ps4-drop').addEventListener('keydown', (ev) => {
        if (ev.key === 'Enter' || ev.key === ' ') {
            ev.preventDefault();
            pickInto = undefined;
            $('ps4-file').multiple = true;
            $('ps4-file').click();
        }
    });
    for (const type of ['dragenter', 'dragover'])
        $('ps4-drop').addEventListener(type, (ev) => {
            ev.preventDefault(); $('ps4-drop').classList.add('over');
        });
    for (const type of ['dragleave', 'drop'])
        $('ps4-drop').addEventListener(type, (ev) => {
            ev.preventDefault(); $('ps4-drop').classList.remove('over');
        });
    $('ps4-drop').addEventListener('drop', (ev) => loadFiles(ev.dataTransfer?.files));

    $('ps4-file').addEventListener('change', (ev) => {
        loadFiles(ev.target.files, pickInto);
        ev.target.value = '';
    });

    $('ps4-slots').addEventListener('click', (ev) => {
        const btn = ev.target.closest('.ps4-pick');
        if (!btn) return;
        pickInto = Number(btn.dataset.i);
        $('ps4-file').multiple = false;
        $('ps4-file').click();
    });

    $('ps4-files').addEventListener('click', (ev) => {
        const get = ev.target.closest('.ps4-get');
        if (get) { getFile(get.dataset.path); return; }
        const put = ev.target.closest('.ps4-put');
        if (put) {
            putPath = put.dataset.path;
            $('ps4-put-file').click();
        }
    });
    $('ps4-put-file').addEventListener('change', (ev) => {
        const f = ev.target.files?.[0];
        ev.target.value = '';
        if (f && putPath) putFile(putPath, f);
    });

    $('ps4-actions').addEventListener('click', (ev) => {
        const btn = ev.target.closest('.action');
        if (btn && !btn.disabled && btn.dataset.key === 'sign') sign();
    });

    $('ps4-outputs').addEventListener('click', (ev) => {
        if (ev.target.closest('.ps4-save') && rebuilt) download(rebuilt, image.name);
    });

    /* Closing drops the save and closes it in the worker. The keys stay
     * there for the rest of this tab, so the next save of the session does
     * not need them again -- they are gone with the tab. */
    $('ps4').addEventListener('close', async () => {
        image = sealed = info = rebuilt = null;
        changed = [];
        if (opened) { opened = false; await call('ps4Close'); }
        $('ps4-outputs').hidden = true;
    });
}
