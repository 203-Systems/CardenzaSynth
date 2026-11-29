// Cardenza output: plays interleaved L/R frames that the page renders on the main thread (the wasm module
// lives there) and posts here. A ring buffer absorbs main-thread jitter; frames are resampled
// linearly from the synth rate (44.1 kHz) when the context runs at another rate.
//
// Messages in:  { samples: Float32Array }    frames at the source rate, in order
//               { reset: true }               drop everything buffered
// Messages out: { consumed, underruns }      totals in source frames, every few render quanta

class CardenzaOutputProcessor extends AudioWorkletProcessor {
  constructor(options) {
    super();
    const opts = (options && options.processorOptions) || {};
    this.step = (opts.sourceRate || sampleRate) / sampleRate;
    this.prefill = opts.prefillFrames || 1024;
    this.reportEvery = opts.reportEveryQuanta || 2;
    this.capacity = 1 << 16; // 65536 frames, about 1.5 s
    this.mask = this.capacity - 1;
    this.ring = new Float32Array(2 * this.capacity);
    this.written = 0; // total source frames received
    this.position = 0; // fractional read position in total source frames
    this.playing = false;
    this.underruns = 0;
    this.quanta = 0;
    this.last = new Float32Array(2);
    this.port.onmessage = (event) => this.receive(event.data);
  }

  receive(data) {
    if (data.reset) {
      this.position = this.written;
      this.playing = false;
      return;
    }
    const samples = data.samples;
    if (!samples) return;
    const count = samples.length / 2;
    for (let index = 0; index < count; index++) {
      const at = 2 * ((this.written + index) & this.mask);
      this.ring[at] = samples[2 * index];
      this.ring[at + 1] = samples[2 * index + 1];
    }
    this.written += count;
    // Never let the writer lap the reader (only after a very long stall).
    if (this.written - this.position > this.capacity - 2) {
      this.position = this.written - this.prefill;
    }
  }

  process(inputs, outputs) {
    const output = outputs[0];
    const frames = output[0].length;
    let index = 0;

    if (!this.playing && this.written - this.position >= this.prefill) this.playing = true;

    if (this.playing) {
      const ring = this.ring;
      const mask = this.mask;
      const step = this.step;
      let position = this.position;
      for (; index < frames; index++) {
        const base = Math.floor(position);
        if (base + 1 >= this.written) break;
        const frac = position - base;
        const at = 2 * (base & mask);
        const next = 2 * ((base + 1) & mask);
        for (let ch = 0; ch < 2; ch++) {
          const a = ring[at + ch];
          output[ch][index] = a + (ring[next + ch] - a) * frac;
        }
        position += step;
      }
      this.position = position;
      if (index < frames) {
        // Underrun: fade the last sample out instead of clicking, then refill before resuming.
        this.underruns++;
        this.playing = false;
      }
    }

    for (let ch = 0; ch < 2; ch++) {
      let tail = index ? output[ch][index - 1] : this.last[ch];
      for (let i = index; i < frames; i++) {
        tail *= 0.96;
        output[ch][i] = tail;
      }
      this.last[ch] = tail;
    }

    if (++this.quanta >= this.reportEvery) {
      this.quanta = 0;
      this.port.postMessage({ consumed: Math.floor(this.position), underruns: this.underruns });
    }
    return true;
  }
}

registerProcessor('cardenza-output', CardenzaOutputProcessor);
