// Microphone capture for the wake word test: turns the browser's audio into
// 16 kHz 16-bit mono chunks of 512 samples (the size the board's AFE hands
// to the detector) and posts them to the page.
class MicCapture extends AudioWorkletProcessor {
  constructor() {
    super();
    this.ratio = sampleRate / 16000; // 1 when the context already runs at 16 kHz
    this.pos = 0;                    // read position, in input samples
    this.acc = 0; this.accN = 0;     // box filter before decimation
    this.prev = 0;
    this.out = new Int16Array(512);
    this.n = 0;
  }
  push(v) {
    const s = Math.max(-1, Math.min(1, v));
    this.out[this.n++] = s < 0 ? s * 32768 : s * 32767;
    if (this.n === this.out.length) {
      this.port.postMessage(this.out, [this.out.buffer]);
      this.out = new Int16Array(512);
      this.n = 0;
    }
  }
  process(inputs) {
    const ch = inputs[0] && inputs[0][0];
    if (!ch) return true;
    if (this.ratio === 1) {
      for (let i = 0; i < ch.length; i++) this.push(ch[i]);
      return true;
    }
    // Other rates: average the input samples that fall in each output
    // sample's slot (a crude low-pass), then decimate.
    for (let i = 0; i < ch.length; i++) {
      this.acc += ch[i]; this.accN++;
      this.pos += 1;
      if (this.pos >= this.ratio) {
        this.pos -= this.ratio;
        this.push(this.acc / this.accN);
        this.acc = 0; this.accN = 0;
      }
    }
    return true;
  }
}
registerProcessor("mic-capture", MicCapture);
