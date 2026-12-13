#!/usr/bin/env node
/*
 * Regression tests for ad pruning in payload/inject.src.js.
 *
 * The payload is an IIFE that hooks JSON.parse at load time. We run it in a
 * vm sandbox with minimal browser stubs, then drive the hooked JSON.parse
 * with response fixtures and assert which objects survive.
 *
 * Run: node scripts/test_ad_exempt.js
 */
'use strict';

var assert = require('node:assert');
var fs = require('node:fs');
var path = require('node:path');
var vm = require('node:vm');

var PAYLOAD = process.env.YTPS5_PAYLOAD || 'inject.src.js';
var SRC = path.join(__dirname, '..', 'payload', PAYLOAD);
var source = fs.readFileSync(SRC, 'utf8');

/* Load the payload and return its hooked JSON.parse plus the XHR/timer
 * bookkeeping the update-gate tests need. */
function loadHook(opts) {
  opts = opts || {};
  /* Use a dedicated JSON object so overriding .parse does not affect this
   * test harness or Node internals. */
  var sandboxJSON = { parse: JSON.parse, stringify: JSON.stringify };
  var noop = function () { return 0; };
  var requests = [];
  var timers = [];

  function FakeXHR() {
    this.status = 0;
    this.responseText = '';
    this.timeout = 0;
    this.onload = null;
    this.onerror = null;
    this._method = '';
    this._url = '';
  }
  FakeXHR.prototype.open = function (method, url) {
    this._method = method;
    this._url = url;
  };
  FakeXHR.prototype.setRequestHeader = function () {};
  FakeXHR.prototype.send = function (body) {
    requests.push({ method: this._method, url: this._url, body: body || '' });
    if (/\/config$/.test(this._url)) {
      this.status = 200;
      this.responseText = JSON.stringify({
        check_update: opts.checkUpdate === false ? false : true
      });
      if (typeof this.onload === 'function') this.onload();
    } else if (/\/update$/.test(this._url) && !opts.offline) {
      this.status = 200;
      this.responseText = JSON.stringify({ version: '1.0.0' });
      if (typeof this.onload === 'function') this.onload();
    }
  };

  function fakeSetTimeout(fn, delay) {
    timers.push({ fn: fn, delay: delay });
    return timers.length;
  }

  var doc = {
    addEventListener: function () {},
    querySelector: function () { return null; },
    querySelectorAll: function () { return []; }
  };
  var win = {
    _yttv: {},
    JSON: sandboxJSON,
    location: { href: 'https://www.youtube.com/watch?v=testvideo', hash: '' },
    addEventListener: function () {}
  };
  var sandbox = {
    window: win,
    document: doc,
    console: { log: function () {}, warn: function () {}, error: function () {} },
    XMLHttpRequest: FakeXHR,
    JSON: sandboxJSON,
    setTimeout: fakeSetTimeout,
    clearTimeout: noop,
    setInterval: noop,
    clearInterval: noop,
    fetch: undefined,
    AbortController: undefined
  };

  vm.createContext(sandbox);
  vm.runInContext(source, sandbox, { filename: 'inject.src.js' });

  function runStartupCheck() {
    for (var i = 0; i < timers.length; i++) {
      if (timers[i].delay === 8000) timers[i].fn();
    }
  }
  function count(pattern) {
    var n = 0;
    for (var i = 0; i < requests.length; i++) {
      if (pattern.test(requests[i].url)) n++;
    }
    return n;
  }

  return {
    parse: win.JSON.parse,
    requests: requests,
    timers: timers,
    runStartupCheck: runStartupCheck,
    count: count
  };
}

var initial = loadHook();
var hook = initial.parse;
function clean(fixture) {
  return hook(JSON.stringify(fixture));
}

var passed = 0;
var failed = 0;
function test(name, fn) {
  try {
    fn();
    passed++;
    console.log('PASS ' + name);
  } catch (e) {
    failed++;
    console.log('FAIL ' + name + ': ' + (e && e.message ? e.message : e));
  }
}

/* (i) Channel logo + subscribe button in the player survive unchanged, even
 * when sibling free text mentions "sponsored". */
var channel = {
  contents: [
    {
      videoOwnerRenderer: {
        thumbnail: { thumbnails: [{ url: 'https://example/logo.png' }] },
        title: { simpleText: 'Example Channel' },
        subscribeButtonRenderer: {
          buttonText: { simpleText: 'Subscribe' },
          subscribed: false,
          enabled: true
        },
        descriptionSnippet: { simpleText: 'Watch the sponsored by X segment' }
      }
    }
  ],
  engagementPanel: {
    engagementPanelRenderer: {
      subscribeButtonRenderer: { buttonText: { simpleText: 'Subscribe' } },
      channelThumbnailSupportedRenderers: { thumbnails: [] }
    }
  }
};

test('videoOwnerRenderer + subscribeButtonRenderer unchanged', function () {
  assert.deepStrictEqual(clean(channel), channel);
});

/* (ii) Comment bodies in frameworkUpdates/entityBatchUpdate survive. The
 * second mutation carries sponsor-looking free text that used to delete it. */
var comments = {
  frameworkUpdates: {
    entityBatchUpdate: {
      mutations: [
        {
          entityKey: 'comment-1',
          payload: {
            commentEntityPayload: {
              properties: { content: { content: 'Nice video!' } }
            }
          }
        },
        {
          entityKey: 'comment-2',
          descriptionSnippet: { simpleText: 'sponsored by X' },
          payload: {
            commentEntityPayload: {
              properties: { content: { content: 'sponsored by X' } }
            }
          }
        }
      ]
    }
  }
};

test('frameworkUpdates/entityBatchUpdate commentEntityPayload unchanged',
  function () {
    assert.deepStrictEqual(clean(comments), comments);
  });

/* Comment threads outside frameworkUpdates are exempt by key, while their
 * free text must not trigger removal. */
var commentThread = {
  contents: [
    {
      commentThreadRenderer: {
        comment: {
          commentRenderer: { contentText: { simpleText: 'sponsored by X' } }
        }
      },
      descriptionSnippet: { simpleText: 'sponsored by X' }
    }
  ]
};

test('commentThreadRenderer with sponsor-like text unchanged', function () {
  assert.deepStrictEqual(clean(commentThread), commentThread);
});

/* (iii) Ad renderers are still removed. */
var ads = {
  playerAds: [{ adSlotRenderer: { slot: 'player' } }],
  adSlots: [{ adSlotRenderer: { slot: 'feed' } }],
  adPlacements: [{ adPlacement: {} }],
  contents: [
    { promotedSparklesWebRenderer: { promo: 1 } },
    { inFeedAdRenderer: { ad: 1 } },
    { adSlotRenderer: { slot: 1 } },
    { videoRenderer: { videoId: 'keep-me' } }
  ],
  adSlotRenderer: { slot: 'top' }
};

test('promotedSparklesWebRenderer/inFeedAdRenderer/adSlotRenderer/playerAds removed',
  function () {
    var out = clean(ads);
    assert.strictEqual(out.playerAds, undefined);
    assert.strictEqual(out.adSlots, undefined);
    assert.strictEqual(out.adPlacements, undefined);
    assert.strictEqual(out.adSlotRenderer, undefined);
    assert.strictEqual(out.contents.length, 1);
    assert.strictEqual(out.contents[0].videoRenderer.videoId, 'keep-me');
  });

/* (iv) A normal videoRenderer whose description mentions "sponsored" must
 * survive: sponsor words in free text no longer count as an ad marker. */
var sponsoredText = {
  contents: [
    {
      videoRenderer: {
        videoId: 'sponsored-text',
        title: { simpleText: 'A video' },
        descriptionSnippet: { simpleText: 'sponsored by X' },
        detailedMetadataSnippets: [
          { snippetText: { simpleText: 'paid promotion' } }
        ]
      }
    }
  ]
};

test('videoRenderer with sponsored descriptionSnippet survives', function () {
  assert.deepStrictEqual(clean(sponsoredText), sponsoredText);
});

/* Sponsor markers that are still ad signals must keep working. */
test('remaining sponsor markers still remove ads', function () {
  var markers = {
    contents: [
      {
        videoRenderer: { videoId: 'a' },
        badges: [{
          metadataBadgeRenderer: {
            label: { simpleText: 'sponsored' },
            style: 'BADGE_STYLE_TYPE_SPONSORED'
          }
        }]
      },
      {
        videoRenderer: { videoId: 'b' },
        badges: [{
          metadataBadgeRenderer: {
            label: { simpleText: 'something' },
            style: 'BADGE_STYLE_TYPE_AD'
          }
        }]
      },
      { videoRenderer: { videoId: 'c' }, isPromoted: true }
    ]
  };
  var out = clean(markers);
  assert.strictEqual(out.contents.length, 0);
});

/* Bare label "ad" is no longer a sponsor marker (SPONSOR_LABEL_RE). */
test('badge labeled only "ad" no longer removes an item', function () {
  var bareAd = {
    contents: [
      {
        videoRenderer: { videoId: 'keep' },
        badges: [{
          metadataBadgeRenderer: {
            label: { simpleText: 'ad' },
            style: 'BADGE_STYLE_TYPE_DEFAULT'
          }
        }]
      }
    ]
  };
  assert.deepStrictEqual(clean(bareAd), bareAd);
});

/* (v) Channel logo inside videoSecondaryInfoRenderer/slimOwnerRenderer and a
 * playerHeaderRenderer.channelThumbnail sibling survive unchanged. An owner
 * badge with a non-ad style and sponsor-like free text must not remove them. */
var channelLogo = {
  contents: [
    {
      videoPrimaryInfoRenderer: { title: { simpleText: 'A video' } },
      videoSecondaryInfoRenderer: {
        owner: {
          videoOwnerRenderer: {
            thumbnail: { thumbnails: [{ url: 'https://example/logo.png' }] },
            title: { simpleText: 'Example Channel' }
          }
        },
        slimOwnerRenderer: {
          thumbnail: { thumbnails: [{ url: 'https://example/logo.png' }] },
          ownerBadges: [{
            metadataBadgeRenderer: {
              label: { simpleText: 'sponsored' },
              style: 'BADGE_STYLE_TYPE_VERIFIED'
            }
          }]
        }
      },
      playerHeaderRenderer: {
        channelThumbnail: { thumbnails: [{ url: 'https://example/logo.png' }] }
      }
    }
  ]
};

test('slimOwnerRenderer logo + playerHeaderRenderer.channelThumbnail unchanged',
  function () {
    assert.deepStrictEqual(clean(channelLogo), channelLogo);
  });

/* (vi) The TV transport "promotedActions" row carries the channel logo,
 * Description and Subscribe actions. It is UI, not an ad, even though the
 * promoted[A-Z] key rule would otherwise match it. */
var transportActions = [
  {
    actionRenderer: {
      title: { simpleText: 'Example Channel' },
      thumbnail: { thumbnails: [{ url: 'https://example/logo.png' }] }
    }
  },
  {
    actionRenderer: {
      title: { simpleText: 'Description' },
      descriptionSnippet: { simpleText: 'sponsored by X' }
    }
  },
  {
    actionRenderer: {
      title: { simpleText: 'Subscribe' },
      subscribeButtonRenderer: { subscribed: false, enabled: true },
      icon: { iconType: 'SUBSCRIBE' }
    }
  }
];
var transportControls = {
  promotedActions: transportActions,
  transportControls: {
    transportControlsRenderer: { promotedActions: transportActions }
  }
};

test('transportControlsRenderer.promotedActions logo/Description/Subscribe unchanged',
  function () {
    assert.deepStrictEqual(clean(transportControls), transportControls);
  });

/* (vii) check_update=0 in config.txt: the startup update check must not hit
 * /update at all. */
test('check_update=false: startup makes no /update request', function () {
  var h = loadHook({ checkUpdate: false });
  assert.strictEqual(h.count(/\/config$/), 1);
  h.runStartupCheck();
  assert.strictEqual(h.count(/\/update$/), 0);
});

/* (viii) Default (no config / check_update=1): startup still asks /update
 * exactly once, as before. */
test('check_update=true: startup makes one /update request', function () {
  var h = loadHook({ checkUpdate: true });
  assert.strictEqual(h.count(/\/config$/), 1);
  h.runStartupCheck();
  assert.strictEqual(h.count(/\/update$/), 1);
});

console.log('\n' + passed + ' passed, ' + failed + ' failed');
if (failed) process.exitCode = 1;
