/**************************************************************************/
/*  web_audio_driver_test.cjs                                             */
/**************************************************************************/
/*                         This file is part of:                          */
/*                             GODOT ENGINE                               */
/*                        https://godotengine.org                         */
/**************************************************************************/
/* Copyright (c) 2014-present Godot Engine contributors (see AUTHORS.md). */
/* Copyright (c) 2007-2014 Juan Linietsky, Ariel Manzur.                  */
/*                                                                        */
/* Permission is hereby granted, free of charge, to any person obtaining  */
/* a copy of this software and associated documentation files (the        */
/* "Software"), to deal in the Software without restriction, including    */
/* without limitation the rights to use, copy, modify, merge, publish,    */
/* distribute, sublicense, and/or sell copies of the Software, and to     */
/* permit persons to whom the Software is furnished to do so, subject to  */
/* the following conditions:                                              */
/*                                                                        */
/* The above copyright notice and this permission notice shall be         */
/* included in all copies or substantial portions of the Software.        */
/*                                                                        */
/* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,        */
/* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF     */
/* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. */
/* IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY   */
/* CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,   */
/* TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE      */
/* SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.                 */
/**************************************************************************/

'use strict';

const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const { test } = require('node:test');

const source = fs.readFileSync(path.join(__dirname, '../../../platform/web/js/libs/library_godot_audio.js'), 'utf8');

function setup() {
	const sources = [];
	const worklets = [];
	let loaded;
	const pending = new Promise((resolve) => { loaded = resolve; });
	function audioNode() {
		return {
			connect(target) { return target; },
			disconnect() {},
			gain: { value: 1 },
		};
	}
	const ctx = {
		currentTime: 0,
		sampleRate: 48000,
		state: 'running',
		destination: audioNode(),
		createGain: audioNode,
		createBufferSource() {
			const node = { ...audioNode(), playbackRate: { value: 1 }, start() {}, stop() {} };
			sources.push(node);
			return node;
		},
		audioWorklet: { addModule() { return pending; } },
		close() { this.state = 'closed'; },
	};
	class AudioWorkletNode {
		constructor() {
			worklets.push(this);
			this.port = { postMessage() {} };
			this.parameters = new Map(['id', 'scale'].map((key) => [key, {
				setValueAtTime: (value) => { this[key] = value; },
			}]));
		}
		disconnect() {}
	}
	const lib = {};
	const sandbox = {
		autoAddDeps() {}, mergeInto: Object.assign, LibraryManager: { library: lib },
		AudioWorkletNode, GodotRuntime: { error: assert.fail },
		GodotConfig: { locate_file: (v) => v },
	};
	// Emscripten emits $GodotAudioWorklet as the runtime global. Keep the
	// library descriptor local so it cannot shadow that global in this test.
	const library = source.replace(/^(const |mergeInto\(LibraryManager\.library, |autoAddDeps\()GodotAudioWorklet/gm, '$1WorkletDescriptor');
	vm.runInNewContext(library, sandbox);
	const driver = sandbox.GodotSampleDriver(ctx, 'position.js');
	sandbox.GodotAudio = lib.$GodotAudio;
	sandbox.GodotAudio.ctx = ctx;
	sandbox.GodotAudio.sample_driver = driver;
	sandbox.GodotAudioWorklet = lib.$GodotAudioWorklet;
	driver.createStream('s', { length: 48000 }, { loopMode: 'forward', loopBegin: 12000, loopEnd: 24000 });
	return { lib, driver, ctx, sources, worklets, loaded, worklet: lib.$GodotAudioWorklet };
}

test('Paused fractional starts wait for resume even if the position worklet arrives later', async () => {
	const t = setup();
	assert.equal(t.lib.godot_audio_sample_start__sig, 'viiiffii');
	const p = t.driver.createPlayback('p', 's');
	p.start(0.375);
	p.pause(true);
	t.loaded();
	await Promise.resolve();
	const node = t.worklets[0];
	assert.equal(node.scale, 0);
	node.port.onmessage({ data: [node.id, 128] });
	assert.equal(p.getPlaybackPosition(), 0.375);
	p.pause(false);
	assert.equal(node.scale, 1);
	node.port.onmessage({ data: [node.id, 6000] });
	assert.equal(p.getPlaybackPosition(), 0.25);
	node.port.onmessage({ data: [node.id, 30000] });
	assert.equal(p.getPlaybackPosition(), 0.375);
});

test('Replaced sources cannot complete or attach a second worklet', async () => {
	const t = setup();
	const p = t.driver.createPlayback('p', 's');
	p.start(0);
	const lateEnd = t.sources[0].onended;
	p.stop();
	p.start(0.25);
	lateEnd();
	t.loaded();
	await Promise.resolve();
	assert.equal(t.worklets.length, 1);
	assert.equal(p.getPlaybackPosition(), 0.25);
	assert.equal(t.driver.getPlayback('p'), p);
	t.driver.removePlayback('p');
	assert.equal(t.worklets[0].port.onmessage, null);
});

test('Audio buses support forward, backward and append operations', () => {
	const { driver } = setup();
	driver.setBusCount(4);
	const second = driver.getBus(2);
	driver.moveBus(2, 1);
	assert.equal(driver.getBus(1), second);
	driver.moveBus(1, 3);
	assert.equal(driver.getBus(2), second);
	driver.moveBus(2, -1);
	assert.equal(driver.getBus(3), second);
	driver.addBusAt(-1);
	assert.ok(driver.getBus(4));
});

test('Closing during asynchronous worklet initialization leaves no live context or node', async () => {
	const t = setup();
	t.driver.createPlayback('p', 's').start(0);
	t.worklet.create(2);
	await new Promise((resolve, reject) => t.lib.$GodotAudio.close_async(resolve, reject));
	t.loaded();
	await Promise.resolve();
	assert.equal(t.lib.$GodotAudio.ctx, null);
	assert.equal(t.ctx.state, 'closed');
	assert.equal(t.worklets.length, 0);
});
