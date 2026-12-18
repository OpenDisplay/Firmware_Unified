// Run the website session driver and KeyStore with a complete-value BLE transport.
const assert = require('node:assert/strict');
const {spawn} = require('node:child_process');
const {createInterface} = require('node:readline');
const [web, binary, scenario, firmware] = process.argv.slice(2);
const {Sec2Session, Selection} = require(web + '/httpdocs/js/od-sec2-session.js');
const fs = require('node:fs');
const old = web.endsWith('/oldsite');
const {KeyStore, memoryStorage, STORE_KEY} = require(web + '/httpdocs/js/od-keystore.js');
const name = 'OD123456';
const storage = memoryStorage();
const keys = () => new KeyStore({storage, persisted: async () => true});

async function run(mode, test) {
  const login = mode !== 'fresh';
  const [mtu, write, notify] = login ? [89,86,85] : [104,101,97];
  const child = spawn(binary, [mode, 'device', mtu, write, notify]);
  const done = new Promise(resolve => child.on('exit', resolve));
  const lines = createInterface({input:child.stdout})[Symbol.asyncIterator]();
  const history = [];
  const queue = [];
  const transport = {
    connected: true,
    capacity: () => ({direct:true, singleRequest:true, subscribed:true, mtu, write, notify}),
    async send(frame) {
      if (scenario !== 'split') assert.equal(queue.length, 0);
      const hex = Buffer.from(frame).toString('hex');
      child.stdin.write(hex + '\n');
      const {value} = await lines.next();
      console.log(hex, '->', value);
      const [draws, writes, calls, sealed, ...replies] = value.split(' ');
      this.counts = [draws, writes, calls, sealed].map(Number);
      queue.push(...replies.map(r => Uint8Array.from(Buffer.from(r, 'hex'))));
      if (scenario === 'split' && frame[1] === 0x56) {
        history.push([frame.length, replies]);
        return;
      }
      assert.equal(replies.length, 1);
      const reply = queue[0];
      history.push([frame.length, reply.length]);
      if (frame[1] === 0x56 || frame[1] === 0x5a) {
        assert.equal(frame[3], 128);
        if (reply[0] === 0) assert.equal(reply[3], 128);
        if (frame.length === 86) {
          assert.equal(frame[5], 86);
          assert.equal(!!(reply[4] & 16), !login);
        }
      }
      if (scenario === 'loss' && !login && frame[1] === 0x56 && frame[2] === 2) {
        this.connected = false;
        queue.length = 0;
      }
    },
    async receive(match) {
      const reply = queue.shift();
      if (reply) assert(match(reply));
      return reply;
    }
  };
  const session = new Sec2Session({name, keyStore:keys(), transport, fragMax:scenario === 'split' ? 20 : 86});
  try {
    await test(session, transport, history);
  } finally {
    child.stdin.end();
    assert.equal(await done, 0);
  }
}

async function protectedCommand(session) {
  const reply = await session.request(Uint8Array.of(0, 15));
  assert.deepEqual([...reply], [0, 15, 0]);
}

async function main() {
  if (scenario === 'unsubscribed') {
    return run('fresh', async (s,t,history) => {
      const capacity = t.capacity();
      t.capacity = () => ({...capacity, subscribed:false});
      await assert.rejects(s.claim({}, new Selection()), {code:'unsupported'});
      assert.deepEqual(history, []);
    });
  }
  if (old && scenario === 'incompatible') {
    return run('fresh', async (s,t,history) => {
      await assert.rejects(s.claim({}), {code:'not_in_claim_mode'});
      assert.deepEqual(history, [[2,19]]);
      assert.deepEqual(t.counts, [0,0,0,0]);
    });
  }
  if (['seed','saved','locked','split'].includes(scenario)) {
    if (scenario === 'seed') {
      assert(old);
      keys().promote(name, '00112233445566778899aabbccddeeff', {uid:'0123456789abcdef'});
    } else {
      const snapshot = JSON.parse(fs.readFileSync('keys.json', 'utf8'));
      for (const [key,value] of Object.entries(snapshot)) storage.setItem(key, value);
    }
    const {uid, confirmed} = keys().get(name);
    assert.equal(uid, '0123456789abcdef');
    assert(confirmed);
    const mode = {seed:'legacy', locked:'locked'}[scenario] || 'resume';
    await run(mode, async (s,t,history) => {
      if (scenario === 'locked') {
        await assert.rejects(s.authenticate(), {code:'locked'});
        assert.deepEqual(t.counts, [0,0,0,0]);
      } else if (scenario === 'split' && firmware === 'current') {
        await assert.rejects(s.authenticate(), {code:'not_authorised'});
        assert.deepEqual(history.slice(1), [20,20,20,20,20,6].map(n => [n,['ff560101']]));
        assert.deepEqual(t.counts, [0,0,0,0]);
      } else {
        await s.authenticate();
        if (scenario === 'split') assert(history.length > 3);
        else assert.deepEqual(history, [[2,19],[86,85],[20,22]]);
        await protectedCommand(s);
      }
    });
    assert.equal(keys().get(name).confirmed, confirmed);
    assert.equal(keys().get(name).uid, uid);
    if (scenario === 'seed') fs.writeFileSync('keys.json', JSON.stringify({[STORE_KEY]:storage.getItem(STORE_KEY)}));
    return;
  }
  const n = Number(scenario) || 1;
  await run('fresh', async (s,t,history) => {
    const claim = s.claim({askCode: ({left}) => 4-left === n ? '004729' : '004728'}, new Selection());
    if (scenario === 'incompatible') {
      await assert.rejects(claim, {code:'unsupported'});
      assert.deepEqual(t.counts, [0,0,0,0]);
      assert.deepEqual(history, [[16,2]]);
    } else if (n === 4) {
      await assert.rejects(claim, {code:'attempts_exhausted'});
      assert.deepEqual(history, [[16,97],[101,72],[101,72],[101,7]]);
      assert.deepEqual(t.counts, [1,0,0,0]);
    } else {
      if (scenario === 'loss') {
        await assert.rejects(claim, {code:'claim_unconfirmed'});
        assert.equal(keys().get(name).candidates.length, 1);
      } else {
        const result = await claim;
        assert.equal(keys().get(name).confirmed, result.key);
      }
      assert.deepEqual(history, [[16,97], ...Array(n-1).fill([101,72]), [101,36],[86,85],[20,22]]);
      assert.deepEqual(t.counts, [1,1,0,0]);
      if (scenario !== 'loss') await protectedCommand(s);
    }
  });
  if (scenario === 'loss') {
    const pending = keys().get(name).candidates[0].key;
    await run('resume', async (s,t) => {
      await s.authenticate();
      assert.equal(keys().get(name).confirmed, pending);
      assert.deepEqual(t.counts, [0,0,0,0]);
      await protectedCommand(s);
      await s.rotate();
    });
    await run('resume', async s => {
      await s.authenticate();
      await protectedCommand(s);
      await s.unclaim();
    });
  }
}
main().catch(error => {console.error(error); process.exitCode = 1;});
