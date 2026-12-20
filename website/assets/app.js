// ReignLaunch 官网脚本
//
// ── 版本 ─────────────────────────────────────────────
// 只从 GitHub 读取（Releases 列表，含 pre-release），显示 tag 与「发布于 X」。
// 站点不保存、也不发布任何版本信息。
//
// ── 下载 ─────────────────────────────────────────────
// 来源：GitHub Releases 的 ReignLaunch.exe（具体 tag），镜像走 gh-proxy。
// 加载时实测速度，自动选最快的；结果在 sessionStorage 缓存 10 分钟。
// 页面上不显示任何来源名称或地址，只有一个下载按钮。

const REPO = 'ShadowForgekin/ReignLaunch';

// 下载地址走 GitHub Releases 的正式版本号（官网的版本信息也来自这里）。
// 注意：仓库的最新 Release 是 pre-release，`releases/latest/download/...`
// 只认非预发布版本，会 404 —— 所以必须用具体 tag。
// 这个 tag 由 fetchReleaseMeta() 取到的最新发布动态更新；这里的值是兜底。
let dlTag = 'v1.5.0-rc3';
const releaseExe = (tag) =>
  `https://github.com/${REPO}/releases/download/${tag}/ReignLaunch.exe`;
const releaseExeProxy = (tag) =>
  `https://gh-proxy.com/${releaseExe(tag)}`;

// 下载候选项：fetchReleaseMeta 拿到最新 tag 后会把这里换掉
let CANDIDATES = [
  { id: 'release', url: releaseExe(dlTag), fallbackUrl: releaseExeProxy(dlTag) },
];

const CACHE_KEY = 'rl_fast_src';
const CACHE_TTL = 10 * 60 * 1000;

const $ = (s) => document.querySelector(s);
const $$ = (s) => [...document.querySelectorAll(s)];

const timeOf = (iso) => {
  const t = Date.parse(iso || '');
  return isNaN(t) ? 0 : t;
};

// ── 版本（GitHub only）─────────────
async function fetchReleaseMeta() {
  for (const u of [
    `https://api.github.com/repos/${REPO}/releases?per_page=20`,
    `https://gh-proxy.com/https://api.github.com/repos/${REPO}/releases?per_page=20`,
  ]) {
    try {
      const r = await fetch(u, { headers: { accept: 'application/vnd.github+json' } });
      if (!r.ok) continue;
      const list = await r.json();
      if (!Array.isArray(list)) continue;

      const usable = list
        .filter((x) => x && !x.draft && x.published_at)
        .sort((a, b) => timeOf(b.published_at) - timeOf(a.published_at));
      if (!usable.length) continue;

      const rel = usable[0];
      const asset = (rel.assets || []).find((a) => /^ReignLaunch\.exe$/i.test(a.name));
      // 同步下载用的 tag，保证和页面显示的版本一致
      if (rel.tag_name) {
        dlTag = rel.tag_name;
        CANDIDATES = [
          { id: 'release', url: releaseExe(dlTag), fallbackUrl: releaseExeProxy(dlTag) },
        ];
      }
      return {
        tag: rel.tag_name,
        published: rel.published_at,
        size: asset ? asset.size : 0,
        notes: rel.body || '',
        _all: usable,
      };
    } catch (_) {}
  }
  return null;
}

// ── 展示 ─────────────────────────────
function fmtDate(ms) {
  if (!ms) return '';
  return new Date(ms).toLocaleDateString('zh-CN', { year: 'numeric', month: 'long', day: 'numeric' });
}

function fmtAgo(ms) {
  if (!ms) return '';
  const d = Date.now() - ms;
  if (d < 0) return '刚刚';
  const day = Math.floor(d / 86400000);
  if (day < 1) {
    const h = Math.floor(d / 3600000);
    return h < 1 ? '刚刚' : `${h} 小时前`;
  }
  if (day < 30) return `${day} 天前`;
  const mo = Math.floor(day / 30);
  return mo < 12 ? `${mo} 个月前` : `${Math.floor(mo / 12)} 年前`;
}

function renderMeta(info) {
  const tag = $('#verTag');
  const vd = $('#verDate');
  const dd = $('#dlDate');
  const meta = $('#dlMeta');

  if (!info) {
    if (tag) tag.textContent = '版本信息获取失败';
    if (vd) vd.textContent = '无法连接 GitHub';
    if (dd) dd.textContent = '';
    if (meta) meta.textContent = 'Windows 7 SP1 及以上 · 64 位';
    return;
  }

  if (tag) tag.textContent = info.tag;

  const t = timeOf(info.published);
  const date = fmtDate(t);

  if (vd) vd.textContent = date ? `发布于 ${date}` : '发布时间未知';
  if (dd) {
    dd.innerHTML = date
      ? `版本 <b>${info.tag}</b> · 发布于 <b>${date}</b>（${fmtAgo(t)}）`
      : `版本 <b>${info.tag}</b>`;
  }
  if (meta) {
    const parts = ['Windows 7 SP1 及以上', '64 位'];
    // 只有拿到可信的大小才显示，避免把重写页/错误页的字节数当成 exe 大小
    const mb = info.size ? (info.size / 1024 / 1024) : 0;
    if (mb >= 1 && mb <= 100) parts.push(`文件大小 ${mb.toFixed(1)} MB`);
    meta.textContent = parts.join(' · ');
  }
}

// 记住当前最快源（不写进 DOM，避免暴露地址）
let bestSrc = null;

// 下载：交给浏览器原生下载（隐藏 <a download> 点击，页面不会被替换）。
// 优先用 gh-proxy 镜像；镜像 8 秒内没响应就自动切回 GitHub 原版地址，
// 并在按钮上给出提示（也写进页面状态）。
const DL_PROBE_TIMEOUT = 8000;

function setDlHint(text) {
  const meta = $('#dlMeta');
  if (!meta) return;
  if (!meta.dataset.orig) meta.dataset.orig = meta.textContent;
  if (text) {
    meta.textContent = text;
  } else {
    meta.textContent = meta.dataset.orig;
  }
}

function downloadVia(btn) {
  const label = btn.dataset.label || btn.textContent;
  if (btn.dataset.busy) return;

  // 源顺序：镜像（gh-proxy）优先 → GitHub 原版兜底
  const mirrored = [];
  const original = [];
  const push = (arr, u) => { if (u && !arr.includes(u)) arr.push(u); };
  if (bestSrc) {
    if (bestSrc.url) push(mirrored, bestSrc.url);
    if (bestSrc.fallbackUrl) push(mirrored, bestSrc.fallbackUrl);
  }
  for (const c of CANDIDATES) {
    push(mirrored, c.fallbackUrl);
    push(original, c.url);
  }
  // 把 github.com 直链归到原版组、其余（gh-proxy）归到镜像组
  const list = [];
  for (const u of [...mirrored, ...original]) {
    if (!list.includes(u)) list.push(u);
  }
  // 按“镜像优先、原版兜底”重排
  list.sort((a, b) => {
    const am = /gh-proxy\.com/.test(a) ? 0 : 1;
    const bm = /gh-proxy\.com/.test(b) ? 0 : 1;
    return am - bm;
  });
  if (!list.length) return;
  btn.dataset.busy = '1';
  btn.textContent = '开始下载…';
  setTimeout(() => { if (btn.dataset.busy && !btn.dataset.switched) btn.textContent = label; }, 1600);

  // 立刻点击下载链接（必须发生在用户点击的调用栈里，否则浏览器会拦截）
  const click = (url) => {
    const a = document.createElement('a');
    a.href = url;
    a.download = 'ReignLaunch.exe';
    a.rel = 'noopener';
    a.style.display = 'none';
    document.body.appendChild(a);
    a.click();
    a.remove();
  };

  // 主源先点一次
  click(list[0]);

  const finish = () => {
    btn.dataset.busy = '';
    btn.dataset.switched = '';
    btn.textContent = label;
    setDlHint('');
  };

  // 依次探测每个源：超时/失败就切下一个，切换时给提示
  const probe = (i) => {
    if (i >= list.length) { finish(); return; }
    const url = list[i];
    const ctrl = new AbortController();
    const timer = setTimeout(() => ctrl.abort(), DL_PROBE_TIMEOUT);
    fetch(url, { method: 'HEAD', signal: ctrl.signal, cache: 'no-store' })
      .then((r) => {
        clearTimeout(timer);
        if (r.ok) {
          btn.dataset.busy = '';
          btn.textContent = label;
          return;
        }
        switchTo(i);
      })
      .catch(() => {
        clearTimeout(timer);
        switchTo(i);
      });
  };

  const switchTo = (i) => {
    const next = list[i + 1];
    if (!next) { finish(); return; }
    const isFallback = !/gh-proxy\.com/.test(next);
    btn.dataset.switched = '1';
    btn.textContent = isFallback ? '镜像超时，改用 GitHub 下载…' : '切换下载源…';
    setDlHint(isFallback
      ? 'gh-proxy.com 超时，已自动改用 GitHub 官方下载地址'
      : '下载源不可用，正在尝试下一个线路…');
    click(next);
    probe(i + 1);
  };

  probe(0);
}

function bindDownloadButtons() {
  for (const id of ['#dlBtn', '#dlBtn2']) {
    const b = $(id);
    if (!b || b.dataset.bound) continue;
    b.dataset.bound = '1';
    b.dataset.label = b.textContent.trim();
    b.addEventListener('click', (e) => { e.preventDefault(); downloadVia(b); });
    b.addEventListener('keydown', (e) => {
      if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); downloadVia(b); }
    });
  }
}

// ── 测速 ─────────────────────────────
// 只拉前 128KB 估算速度，避免把整个 exe 下两遍
async function measure(c, want = 131072, limitMs = 3200) {
  const probe = async (url) => {
    const ctrl = new AbortController();
    const timer = setTimeout(() => ctrl.abort(), limitMs);
    const t0 = performance.now();
    try {
      const r = await fetch(url, {
        headers: { Range: `bytes=0-${want - 1}` },
        signal: ctrl.signal,
        cache: 'no-store',
      });
      if (!r.ok && r.status !== 206) { clearTimeout(timer); return null; }
      if (!r.body) { clearTimeout(timer); return null; }

      const reader = r.body.getReader();
      let got = 0;
      while (got < want) {
        const { done, value } = await reader.read();
        if (done) break;
        got += value.length;
      }
      try { await reader.cancel(); } catch (_) {}
      clearTimeout(timer);

      if (got < 8192) return null;
      const ms = Math.max(1, performance.now() - t0);
      return { kbps: (got / 1024) / (ms / 1000), ms };
    } catch (_) {
      clearTimeout(timer);
      return null;
    }
  };

  const main = await probe(c.url);
  if (main) {
    // 主源可用就顺便看一下镜像，下载时能直接切
    const fb = c.fallbackUrl ? await probe(c.fallbackUrl) : null;
    return { id: c.id, url: c.url, kbps: main.kbps, ms: main.ms, fallbackUrl: c.fallbackUrl };
  }
  if (c.fallbackUrl) {
    const fb = await probe(c.fallbackUrl);
    if (fb) return { id: c.id, url: c.fallbackUrl, kbps: fb.kbps, ms: fb.ms, fallbackUrl: null };
  }
  return null;
}

function readCache() {
  try {
    const raw = sessionStorage.getItem(CACHE_KEY);
    if (!raw) return null;
    const o = JSON.parse(raw);
    if (!o || Date.now() - o.at > CACHE_TTL) return null;
    return CANDIDATES.find((x) => x.id === o.id) || null;
  } catch (_) {
    return null;
  }
}

function writeCache(id) {
  try { sessionStorage.setItem(CACHE_KEY, JSON.stringify({ id, at: Date.now() })); } catch (_) {}
}

async function pickFastest() {
  const cached = readCache();
  if (cached) return cached;

  const results = (await Promise.all(CANDIDATES.map((c) => measure(c)))).filter(Boolean);
  if (!results.length) return CANDIDATES[0];

  results.sort((a, b) => b.kbps - a.kbps);
  writeCache(results[0].id);
  const best = results[0];
  const found = CANDIDATES.find((c) => c.id === best.id);
  return found ? { ...found, url: best.url, fallbackUrl: best.fallbackUrl } : CANDIDATES[0];
}

// GitHub Release 里 exe 的大小（唯一可信来源，不再读站点文件）
// 直接用 release metadata 的 asset.size，轻量、不需要额外请求
function githubSize(info) {
  return info && info.size ? info.size : 0;
}

// ── 官方公告 ─────────────────────────
// 置顶公告（写死，永远显示，不依赖网络）+ GitHub Releases 的 body 作为历史公告
const PINNED_NEWS = [
  {
    tag: '公告',
    tagClass: '',
    title: '1.0.0 正式版暂缓发布',
    date: '2026年12月16日',
    body: '由于 RC 3 存在较多已知 BUG，暂时先不发布该版本。正在修复中，待问题解决后会再发布新版本，感谢大家的耐心等待。',
  },
];

function renderAnnouncements(info) {
  const box = $('#newsList');
  if (!box) return;
  const esc = (s) => String(s == null ? '' : s)
    .replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
  const mdToHtml = (s) => esc(s)
    .replace(/^###\s+(.+)$/gm, '<strong>$1</strong>')
    .replace(/^##\s+(.+)$/gm, '<strong>$1</strong>')
    .replace(/^#\s+(.+)$/gm, '<strong>$1</strong>')
    .replace(/\*\*(.+?)\*\*/g, '<strong>$1</strong>')
    .replace(/^- /gm, '· ');

  // 置顶公告 + GitHub Releases 历史公告，合并后统一按时间倒序（新→旧）
  const pinned = PINNED_NEWS.map((n) => ({
    sortTime: timeOf(n.date.replace(/年|月/g, "-").replace(/日/g, "")),
    html: `<article class="news-item">
    <span class="news-tag ${n.tagClass}">${esc(n.tag)}</span>
    <h3>${esc(n.title)}</h3>
    ${n.date ? `<p class="news-meta">${esc(n.date)}</p>` : ''}
    <p>${esc(n.body)}</p>
  </article>`,
  }));
  const rels = (info && (info._all || [info]) || [])
    .filter((r) => r && !r.draft && r.published_at)
    .slice(0, 8)
    .map((r) => {
      const date = fmtDate(timeOf(r.published_at));
      const isPre = r.prerelease ? '<span class="news-tag">预发布</span>' : '<span class="news-tag ok">正式版</span>';
      return {
        sortTime: timeOf(r.published_at),
        html: `<article class="news-item">
        ${isPre}
        <h3>${esc(r.tag_name || r.name || '未命名版本')}</h3>
        <p class="news-meta">${date ? '发布于 ' + date : ''}</p>
        <div class="news-body">${(r.body || '').trim() ? mdToHtml((r.body || '').trim()) : '（无说明）'}</div>
      </article>`,
      };
    });
  const all = pinned.concat(rels).sort((a, b) => b.sortTime - a.sortTime);
  box.innerHTML = all.map((x) => x.html).join('');
}
// ── 顶部切换（下载 / 官方公告）─────────
function initNavTabs() {
  const tabs = $$('.nav-tab');
  const views = { download: $('#view-download'), news: $('#view-news') };
  const links = $('#navLinks');
  tabs.forEach((btn) => {
    btn.addEventListener('click', () => {
      const v = btn.dataset.view;
      tabs.forEach((b) => b.classList.toggle('active', b === btn));
      Object.keys(views).forEach((k) => {
        if (views[k]) views[k].classList.toggle('active', k === v);
      });
      if (links) links.style.display = (v === 'news') ? 'none' : '';
      // 置顶公告在任何情况下都能立即显示（不依赖 GitHub）
      if (v === 'news' && !window.__newsRendered) {
        renderAnnouncements(null);
      }
      window.scrollTo({ top: 0, behavior: 'smooth' });
    });
  });
}

// ── 启动 ─────────────────────────────
async function init() {
  initNavTabs();
  const info = await fetchReleaseMeta();
  // 大小直接用 GitHub Release 返回的 asset.size，不再读站点文件
  if (info) info.size = githubSize(info);
  renderMeta(info);
  // 首屏顺带把公告渲染好（置顶公告即使没有网络也会显示）
  renderAnnouncements(info);
  window.__newsRendered = true;

  bindDownloadButtons();
  // 不在页面加载时跑测速：那会卡住 3 秒多并抢带宽。
  // 并行分片下载时每个源都会被用到，不需要预先挑最快。
  pickFastest().then((s) => { bestSrc = s; }).catch(() => {});
}

// ── 其他 ─────────────────────────────
const y = $('#year');
if (y) y.textContent = new Date().getFullYear();

const reduce = window.matchMedia('(prefers-reduced-motion: reduce)').matches;
if (!reduce && 'IntersectionObserver' in window) {
  const io = new IntersectionObserver((entries) => {
    for (const e of entries) {
      if (e.isIntersecting) {
        e.target.style.opacity = '1';
        e.target.style.transform = 'translateY(0)';
        io.unobserve(e.target);
      }
    }
  }, { threshold: 0.12 });

  $$('.card, .shot, .steps li').forEach((el) => {
    el.style.opacity = '0';
    el.style.transform = 'translateY(14px)';
    el.style.transition = 'opacity .5s ease, transform .5s ease';
    io.observe(el);
  });
}

init();
