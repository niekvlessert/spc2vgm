const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawnSync } = require('node:child_process');
const { spc } = require('./fixture.cjs');
const root = path.resolve(__dirname, '..');
const temporary = fs.mkdtempSync(path.join(os.tmpdir(), 'spc2vgm-web-'));
const wasmPath = path.join(root, 'web/dist/spc2vgm.js');
if (!fs.existsSync(wasmPath)) throw new Error('web/dist/spc2vgm.js is missing; run scripts/build_web.sh first');
const create = require(wasmPath);
const native = [
  path.join(root, 'build-native/spc2vgm'),
  path.join(root, 'build-native/Release/spc2vgm.exe'),
  path.join(root, 'build/Release/spc2vgm.exe')
].find(candidate => fs.existsSync(candidate));
if (!native) throw new Error('native spc2vgm executable not found');

async function main() {
  try {
    for (const [name, settings] of [['tone', {}], ['noise', { noise: true }], ['echo', { echo: true }]]) {
      const bytes = spc(settings), input = path.join(temporary, `${name}.spc`);
      fs.writeFileSync(input, bytes);

      // Default output format is Fur: native and WebAssembly must emit identical bytes.
      const furOutput = path.join(temporary, `${name}.fur`);
      const furArgs = ['--playback', '3'];
      const furNative = spawnSync(native, [input, '-o', furOutput, ...furArgs], { encoding: 'utf8' });
      assert.equal(furNative.status, 0, furNative.stdout + furNative.stderr);
      const expectedFur = fs.readFileSync(furOutput);
      assert.equal(expectedFur.subarray(0, 16).toString(), '-Furnace module-');
      assert.equal(expectedFur.readUInt16LE(16), 157);
      for (const tag of ['INFO', 'INS2', 'SMP2', 'PATN'])
        assert.ok(expectedFur.includes(Buffer.from(tag)), `${name}: Fur is missing ${tag}`);

      const furLogs = [];
      const furMod = await create({ noInitialRun: true, print: line => furLogs.push(line), printErr: line => furLogs.push(line) });
      furMod.FS.mkdir('/input'); furMod.FS.mkdir('/output'); furMod.FS.writeFile('/input/test.spc', bytes);
      assert.equal(furMod.callMain(['/input/test.spc', '-o', '/output/test.fur', ...furArgs]), 0, furLogs.join('\n'));
      const actualFur = Buffer.from(furMod.FS.readFile('/output/test.fur'));
      assert.deepEqual(actualFur, expectedFur, `${name}: native / WASM Fur bytes differ`);
      console.log(`${name}: native and WebAssembly Fur identical (${actualFur.length} bytes)`);

      if (name === 'tone') {
        const rawOutput = path.join(temporary, `${name}-raw.fur`);
        const rawArgs = ['--playback', '3', '--fur-notes', 'raw'];
        const rawNative = spawnSync(native, [input, '-o', rawOutput, ...rawArgs], { encoding: 'utf8' });
        assert.equal(rawNative.status, 0, rawNative.stdout + rawNative.stderr);
        const expectedRaw = fs.readFileSync(rawOutput);
        assert.notDeepEqual(expectedRaw, expectedFur, 'raw and normal Fur modes should differ');
        const rawLogs = [];
        const rawMod = await create({ noInitialRun: true, print: line => rawLogs.push(line), printErr: line => rawLogs.push(line) });
        rawMod.FS.mkdir('/input'); rawMod.FS.mkdir('/output'); rawMod.FS.writeFile('/input/test.spc', bytes);
        assert.equal(rawMod.callMain(['/input/test.spc', '-o', '/output/test.fur', ...rawArgs]), 0, rawLogs.join('\n'));
        const actualRaw = Buffer.from(rawMod.FS.readFile('/output/test.fur'));
        assert.deepEqual(actualRaw, expectedRaw, 'native / WASM raw Fur bytes differ');
        console.log('tone: normal and raw Fur modes native/WASM identical');

        const tempoOutput = path.join(temporary, `${name}-tempo.fur`);
        const tempoArgs = ['--playback', '3', '--tempo', '140'];
        const tempoNative = spawnSync(native, [input, '-o', tempoOutput, ...tempoArgs], { encoding: 'utf8' });
        assert.equal(tempoNative.status, 0, tempoNative.stdout + tempoNative.stderr);
        const expectedTempo = fs.readFileSync(tempoOutput);
        const tempoLogs = [];
        const tempoMod = await create({ noInitialRun: true, print: line => tempoLogs.push(line), printErr: line => tempoLogs.push(line) });
        tempoMod.FS.mkdir('/input'); tempoMod.FS.mkdir('/output'); tempoMod.FS.writeFile('/input/test.spc', bytes);
        assert.equal(tempoMod.callMain(['/input/test.spc', '-o', '/output/test.fur', ...tempoArgs]), 0, tempoLogs.join('\n'));
        const actualTempo = Buffer.from(tempoMod.FS.readFile('/output/test.fur'));
        assert.deepEqual(actualTempo, expectedTempo, 'native / WASM timed Fur bytes differ');
        console.log('tone: manual tempo Fur native/WASM identical');
      }

      // Explicit VGM mode retains the OPL4 pipeline and libvgm-compatible header.
      const vgmOutput = path.join(temporary, `${name}.vgm`);
      const vgmArgs = ['--format', 'vgm', '--auto-playback', '--prune-samples', '--jobs', '1', '--playback', '3'];
      const vgmNative = spawnSync(native, [input, '-o', vgmOutput, ...vgmArgs], { encoding: 'utf8' });
      assert.equal(vgmNative.status, 0, vgmNative.stdout + vgmNative.stderr);
      const expectedVgm = fs.readFileSync(vgmOutput);
      assert.equal(expectedVgm.subarray(0, 4).toString(), 'Vgm ');
      assert.equal(expectedVgm.readUInt32LE(0x60) & 0x3fffffff, 33868800);

      const vgmLogs = [];
      const vgmMod = await create({ noInitialRun: true, print: line => vgmLogs.push(line), printErr: line => vgmLogs.push(line) });
      vgmMod.FS.mkdir('/input'); vgmMod.FS.mkdir('/output'); vgmMod.FS.writeFile('/input/test.spc', bytes);
      assert.equal(vgmMod.callMain(['/input/test.spc', '-o', '/output/test.vgm', ...vgmArgs]), 0, vgmLogs.join('\n'));
      const actualVgm = Buffer.from(vgmMod.FS.readFile('/output/test.vgm'));
      assert.deepEqual(actualVgm, expectedVgm, `${name}: native / WASM VGM bytes differ`);
      console.log(`${name}: native and WebAssembly VGM identical (${actualVgm.length} bytes)`);

      if (name === 'tone') {
        fs.mkdirSync(path.join(root, 'build-web/test-fixtures'), { recursive: true });
        fs.writeFileSync(path.join(root, 'build-web/test-fixtures/tone.spc'), bytes);
      }
    }

    const createOptimizer = require(path.join(root, 'web/dist/vgm_cmp.js'));
    const optimizer = await createOptimizer({ noInitialRun: true, print() {}, printErr() {} });
    const source = fs.readFileSync(path.join(temporary, 'tone.vgm'));
    optimizer.FS.writeFile('/in.vgm', source);
    assert.equal(optimizer.callMain(['/in.vgm', '/out.vgm']), 0);
    const optimized = optimizer.FS.analyzePath('/out.vgm').exists ? optimizer.FS.readFile('/out.vgm') : source;
    assert.equal(Buffer.from(optimized).subarray(0, 4).toString(), 'Vgm ');
    assert.ok(optimized.length <= source.length);
    console.log(`vgm_cmp: ${source.length} -> ${optimized.length} bytes`);

    const bad = await create({ noInitialRun: true, print() {}, printErr() {} });
    bad.FS.writeFile('/bad.spc', new Uint8Array(20));
    assert.notEqual(bad.callMain(['/bad.spc', '-o', '/out/bad.fur', '--jobs', '1']), 0);
    console.log('Invalid SPC rejected');
    process.exitCode = 0; // Emscripten mirrors the deliberately failing callMain to Node.
  } finally { fs.rmSync(temporary, { recursive: true, force: true }); }
}
main().catch(error => { console.error(error); process.exitCode = 1; });
