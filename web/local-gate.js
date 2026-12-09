// 游客账号闸门：2 秒提示自动消失 -> 注册/登录 -> 自动进游戏。
// 关键：客户端每次加载都会重新生成游客 id，这里截它的随机源，
// 让它的 id 永远等于我们注册时下发的 token（这样名字和背包才稳得住）。
(() => {
  'use strict';
  if (window.__worldGate) return;
  window.__worldGate = { ready: false };

  const PINNED = localStorage.getItem('cp6_local_token');
  if (PINNED && PINNED.length === 64) {
    const bytes = new Uint8Array(32);
    for (let i = 0; i < 32; i++) bytes[i] = parseInt(PINNED.slice(i * 2, i * 2 + 2), 16);
    const nativeGet = crypto.getRandomValues.bind(crypto);
    let served = false;
    crypto.getRandomValues = function (array) {
      if (!served && array && array.length === 32 && array.BYTES_PER_ELEMENT === 1) {
        served = true;
        array.set(bytes);
        return array;
      }
      return nativeGet(array);
    };
    window.__worldGate.pinned = PINNED;
  }

  // 客户端的全局按键监听会 preventDefault，把浮层输入框的字吞掉。
  (() => {
    const KEY_EVENTS = new Set([
      'keydown', 'keypress', 'keyup', 'beforeinput', 'input',
      'compositionstart', 'compositionend', 'textInput', 'paste',
    ]);
    const nativeAdd = EventTarget.prototype.addEventListener;
    EventTarget.prototype.addEventListener = function (type, listener, options) {
      if (KEY_EVENTS.has(type) && (this === window || this === document) && typeof listener === 'function') {
        return nativeAdd.call(this, type, function (event) {
          const target = event.target;
          if (target && target.closest && target.closest('#world-gate')) return undefined;
          return listener.call(this, event);
        }, options);
      }
      return nativeAdd.call(this, type, listener, options);
    };
  })();

  const layer = document.createElement('div');
  layer.id = 'world-gate';
  layer.innerHTML = `
    <style>
      #world-gate{position:fixed;inset:0;z-index:50;display:flex;align-items:center;justify-content:center;
        background:rgba(0,0,0,.55);font:700 17px Game,'Microsoft YaHei',sans-serif;color:#fff}
      #world-gate .card{background:#1d1d1d;border-radius:14px;padding:22px 26px;min-width:330px;max-width:90vw;
        box-shadow:0 12px 44px rgba(0,0,0,.6)}
      #world-gate h1{font-size:20px;margin:0 0 12px;text-align:center}
      #world-gate .tabs{display:flex;gap:8px;margin-bottom:12px}
      #world-gate .tab{flex:1;text-align:center;padding:9px 0;border-radius:9px;background:#2a2a2a;color:#9a9a9a;cursor:pointer}
      #world-gate .tab.on{background:#4caf50;color:#fff}
      #world-gate input{width:100%;box-sizing:border-box;margin-bottom:10px;border-radius:9px;border:2px solid #3a3a3a;
        background:#111;color:#fff;padding:10px 12px;font:700 16px Game,'Microsoft YaHei',sans-serif}
      #world-gate input:focus{outline:0;border-color:#4caf50}
      #world-gate button{border:0;border-radius:9px;padding:11px 18px;font:700 17px Game,'Microsoft YaHei',sans-serif;cursor:pointer}
      #world-gate .go{background:#4caf50;color:#fff;width:100%}
      #world-gate .go[disabled]{background:#3a4a3a;color:#8f9a8f;cursor:default}
      #world-gate .hint{font-size:13px;color:#a8a8a8;text-align:center;margin:0 0 12px}
      #world-gate .err{color:#ff8a80;font-size:13px;min-height:18px;margin:6px 0 0;text-align:center}
      #world-gate .count{font-size:38px;color:#4caf50;text-align:center;margin:4px 0 2px}
    </style>
    <div class="card">
      <div id="wg-splash">
        <h1>游客账号</h1>
        <p class="hint">本服只开放游客账号，名字 + 密码登录</p>
        <div class="count" id="wg-count">2</div>
      </div>
      <div id="wg-panel" style="display:none">
        <h1>游客账号</h1>
        <div class="tabs">
          <div class="tab on" id="wg-tab-reg">注册新号</div>
          <div class="tab" id="wg-tab-login">登录</div>
        </div>
        <p class="hint" id="wg-hint">名字不能重复，进去后不能修改</p>
        <input id="wg-name" maxlength="13" placeholder="名字（3~13 位字母数字）" autocomplete="off" spellcheck="false">
        <input id="wg-pass" type="password" maxlength="32" placeholder="密码（至少 4 位）" autocomplete="off">
        <button class="go" id="wg-submit" disabled>创建账号</button>
        <p class="err" id="wg-err"></p>
      </div>
    </div>`;
  document.body.appendChild(layer);

  const $ = (id) => layer.querySelector(id);
  const nameInput = $('#wg-name');
  const passInput = $('#wg-pass');
  const submitBtn = $('#wg-submit');
  const err = $('#wg-err');
  const hint = $('#wg-hint');
  let mode = 'register';

  let seconds = 2;
  const count = $('#wg-count');
  const timer = setInterval(() => {
    seconds -= 1;
    if (seconds > 0) {
      count.textContent = String(seconds);
      return;
    }
    clearInterval(timer);
    $('#wg-splash').style.display = 'none';
    $('#wg-panel').style.display = 'block';
    nameInput.focus();
  }, 1000);

  const NAME_RE = /^[A-Za-z0-9_-]{3,13}$/;
  function refresh() {
    const name = nameInput.value.trim();
    submitBtn.disabled = !(NAME_RE.test(name) && !/[-_]{2}/.test(name) && passInput.value.length >= 4);
    if (!submitBtn.disabled) err.textContent = '';
  }
  nameInput.addEventListener('input', refresh);
  passInput.addEventListener('input', refresh);
  passInput.addEventListener('keydown', (e) => {
    if (e.key === 'Enter' && !submitBtn.disabled) submit();
  });

  $('#wg-tab-reg').addEventListener('click', () => {
    mode = 'register';
    $('#wg-tab-reg').classList.add('on');
    $('#wg-tab-login').classList.remove('on');
    submitBtn.textContent = '创建账号';
    hint.textContent = '名字不能重复，进去后不能修改';
    err.textContent = '';
  });
  $('#wg-tab-login').addEventListener('click', () => {
    mode = 'login';
    $('#wg-tab-login').classList.add('on');
    $('#wg-tab-reg').classList.remove('on');
    submitBtn.textContent = '登录';
    hint.textContent = '用注册时的名字和密码登录';
    err.textContent = '';
  });

  function tapCanvas(offsetY, offsetX) {
    const canvas = document.getElementById('canvas');
    if (!canvas) return;
    const rect = canvas.getBoundingClientRect();
    const x = rect.left + rect.width / 2 + (offsetX || 0);
    const y = rect.top + rect.height / 2 + offsetY;
    try {
      const touch = new Touch({
        identifier: 1, target: canvas, clientX: x, clientY: y,
        pageX: x, pageY: y, screenX: x, screenY: y,
      });
      canvas.dispatchEvent(new TouchEvent('touchstart', {
        bubbles: true, cancelable: true, composed: true,
        touches: [touch], targetTouches: [touch], changedTouches: [touch],
      }));
      canvas.dispatchEvent(new TouchEvent('touchend', {
        bubbles: true, cancelable: true, composed: true,
        touches: [], targetTouches: [], changedTouches: [touch],
      }));
    } catch (e) {
      /* Touch 不可用就交给玩家手点 */
    }
  }

  function autoEnter() {
    const canvas = document.getElementById('canvas');
    const scale = (canvas ? canvas.clientHeight : 707) / 707;
    try { tapCanvas(-45 * scale, 0); } catch (e) { /* ignore */ }
    for (let index = 1; index <= 12; index++) {
      setTimeout(() => {
        try { tapCanvas(12 * scale, 48 * scale); } catch (e) { /* ignore */ }
      }, index * 700);
    }
  }

  async function submit() {
    const name = nameInput.value.trim();
    const password = passInput.value;
    submitBtn.disabled = true;
    submitBtn.textContent = mode === 'register' ? '创建中…' : '登录中…';
    const path = mode === 'register' ? '/local/register' : '/local/login';
    const url = `${path}?name=${encodeURIComponent(name)}&password=${encodeURIComponent(password)}`;
    try {
      const res = await fetch(url, { cache: 'no-store' });
      const body = await res.json();
      if (!res.ok || !body.ok) {
        submitBtn.disabled = false;
        submitBtn.textContent = mode === 'register' ? '创建账号' : '登录';
        err.textContent =
          body.error === 'taken' ? '这个名字已经被注册了' :
          body.error === 'nouser' ? '没有这个账号，先注册' :
          body.error === 'badpass' ? '密码不对' :
          body.error === 'invalid' ? '名字 3~13 位字母数字，密码至少 4 位' : '出错了，请重试';
        return;
      }
      localStorage.setItem('cp6_player_id', body.token);
      localStorage.setItem('cp6_local_name', body.name);
      localStorage.setItem('cp6_local_token', body.token);
      window.__worldGate.name = body.name;
      try {
        await fetch(`/local/claim?name=${encodeURIComponent(body.name)}`, { cache: 'no-store' });
      } catch (error) {
        /* 名字认领失败也不阻塞进游戏 */
      }
      layer.remove();
      window.__worldGate.ready = true;
      setTimeout(autoEnter, 400);
    } catch (e) {
      submitBtn.disabled = false;
      submitBtn.textContent = mode === 'register' ? '创建账号' : '登录';
      err.textContent = '网络错误，请重试';
    }
  }
  submitBtn.addEventListener('click', submit);

  // 只拦第三方网址，不再挡画布点击（否则会把「开始」也挡住）
  const BLOCKED_URL = /(^|\.)florr\.io|discord\.com|discordapp\.com|appleid\.apple\.com|xsolla\.com|accounts\.google\.com/i;
  const nativeOpen = window.open;
  window.open = function (url, ...rest) {
    if (url && BLOCKED_URL.test(String(url))) return null;
    return nativeOpen.call(window, url, ...rest);
  };
  document.addEventListener('click', (event) => {
    const link = event.target && event.target.closest ? event.target.closest('a[href]') : null;
    if (link && BLOCKED_URL.test(link.href)) {
      event.preventDefault();
      event.stopImmediatePropagation();
    }
  }, true);
  const observer = new MutationObserver((mutations) => {
    for (const mutation of mutations) {
      for (const node of mutation.addedNodes) {
        if (node.tagName === 'IFRAME' && BLOCKED_URL.test(node.src || '')) node.remove();
      }
    }
  });
  observer.observe(document.body, { childList: true, subtree: true });
})();
