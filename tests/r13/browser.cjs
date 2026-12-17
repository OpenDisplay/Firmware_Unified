// Run the website session driver and KeyStore with a complete-value BLE transport.
const assert = require('node:assert/strict');
const {spawn} = require('node:child_process');
const {createInterface} = require('node:readline');
const [web, binary, scenario] = process.argv.slice(2);
const {Sec2Session, Selection} = require(web + '/httpdocs/js/od-sec2-session.js');
const {KeyStore, memoryStorage} = require(web + '/httpdocs/js/od-keystore.js');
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
  const transport = {
    connected: true,
    capacity: () => ({direct:true, singleRequest:true, subscribed:true, mtu, write, notify}),
    async send(frame) {
      assert(!this.reply);
      const hex = Buffer.from(frame).toString('hex');
      child.stdin.write(hex + '\n');
      const {value} = await lines.next();
      console.log(hex, '->', value);
      const [draws, writes, calls, sealed, ...replies] = value.split(' ');
      this.counts = [draws, writes, calls, sealed].map(Number);
      assert.equal(replies.length, 1);
      this.reply = Uint8Array.from(Buffer.from(replies[0], 'hex'));
      history.push([frame.length, this.reply.length]);
      if (frame[1] === 0x56 || frame[1] === 0x5a) {
        assert.equal(frame[3], 128);
        if (this.reply[0] === 0) assert.equal(this.reply[3], 128);
        if (frame.length === 86) {
          assert.equal(frame[5], 86);
          assert.equal(!!(this.reply[4] & 16), !login);
        }
      }
      if (scenario === 'loss' && !login && frame[1] === 0x56 && frame[2] === 2) {
        this.connected = false;
        this.reply = null;
      }
    },
    async receive(match) {
      const reply = this.reply;
      this.reply = null;
      if (reply) assert(match(reply));
      return reply;
    }
  };
  const session = new Sec2Session({name, keyStore:keys(), transport});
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
  if (scenario === 'saved' || scenario === 'locked') {
    keys().promote(name, '00112233445566778899aabbccddeeff', {uid:'0123456789abcdef'});
    return run(scenario === 'saved' ? 'legacy' : 'locked', async (s,t) => {
      if (scenario === 'locked') {
        await assert.rejects(s.authenticate(), {code:'locked'});
        assert.deepEqual(t.counts, [0,0,0,0]);
      } else {
        await s.authenticate();
        await protectedCommand(s);
      }
    });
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
