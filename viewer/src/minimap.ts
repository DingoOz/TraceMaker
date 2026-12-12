// SPDX-License-Identifier: GPL-3.0-or-later
// Interactive corner minimap showing the board overview and current camera viewport; click or drag to pan.
import type { Camera } from './camera';
import { css, layerColor, theme } from './colors';
import type { Scene } from './scene';

export class Minimap {
  readonly canvas: HTMLCanvasElement;
  private ctx: CanvasRenderingContext2D | null;
  private dragging = false;
  private tf = { scale: 1, ox: 0, oy: 0 };

  onPan: (wx: number, wy: number) => void = () => {};

  constructor(parent: HTMLElement) {
    this.canvas = document.createElement('canvas');
    this.canvas.className = 'panel minimap';
    this.canvas.width = 190;
    this.canvas.height = 128;
    this.canvas.title = 'Minimap: click or drag to pan (N toggles)';
    this.ctx = this.canvas.getContext('2d');
    parent.appendChild(this.canvas);

    const emitPan = (e: PointerEvent) => {
      const r = this.canvas.getBoundingClientRect();
      const px = (e.clientX - r.left) * (this.canvas.width / Math.max(1, r.width));
      const py = (e.clientY - r.top) * (this.canvas.height / Math.max(1, r.height));
      const wx = (px - this.tf.ox) / this.tf.scale;
      const wy = (py - this.tf.oy) / this.tf.scale;
      this.onPan(wx, wy);
    };

    this.canvas.addEventListener('pointerdown', (e) => {
      e.stopPropagation();
      this.dragging = true;
      this.canvas.setPointerCapture(e.pointerId);
      emitPan(e);
    });
    this.canvas.addEventListener('pointermove', (e) => {
      if (!this.dragging) return;
      emitPan(e);
    });
    const end = () => { this.dragging = false; };
    this.canvas.addEventListener('pointerup', end);
    this.canvas.addEventListener('pointercancel', end);
  }

  setVisible(show: boolean) {
    this.canvas.classList.toggle('hidden', !show);
  }

  render(scene: Scene, cam: Camera, visible: boolean[]) {
    const ctx = this.ctx;
    if (!ctx || this.canvas.classList.contains('hidden')) return;
    const W = this.canvas.width, H = this.canvas.height;
    ctx.clearRect(0, 0, W, H);
    if (!scene.loaded) return;

    const [bx0, by0, bx1, by1] = scene.bbox;
    const bw = Math.max(bx1 - bx0, 1);
    const bh = Math.max(by1 - by0, 1);
    const pad = 8;
    const scale = Math.min((W - 2 * pad) / bw, (H - 2 * pad) / bh);
    const ox = (W - bw * scale) / 2 - bx0 * scale;
    const oy = (H - bh * scale) / 2 - by0 * scale;
    this.tf = { scale, ox, oy };
    const sx = (x: number) => ox + x * scale;
    const sy = (y: number) => oy + y * scale;

    // Board outline / bbox
    ctx.strokeStyle = 'rgba(190, 210, 245, 0.45)';
    ctx.lineWidth = 1;
    ctx.strokeRect(sx(bx0), sy(by0), bw * scale, bh * scale);

    // Tracks (thin overview)
    const nLayers = Math.max(1, scene.layerNames.length);
    ctx.lineWidth = 1;
    let drawn = 0;
    for (const t of scene.tracks.values()) {
      if (!visible[t.layer]) continue;
      ctx.strokeStyle = css(layerColor(t.layer, nLayers));
      ctx.beginPath();
      ctx.moveTo(sx(t.ax), sy(t.ay));
      ctx.lineTo(sx(t.bx), sy(t.by));
      ctx.stroke();
      if (++drawn > 8000) break;
    }

    // Vias
    ctx.fillStyle = css(theme.via);
    let vdrawn = 0;
    for (const v of scene.vias.values()) {
      ctx.fillRect(sx(v.x) - 0.8, sy(v.y) - 0.8, 1.6, 1.6);
      if (++vdrawn > 3000) break;
    }

    // Current camera viewport rectangle
    const [vx0, vy0] = cam.toWorld(0, 0);
    const [vx1, vy1] = cam.toWorld(cam.width, cam.height);
    const rx0 = sx(vx0), ry0 = sy(vy0), rw = (vx1 - vx0) * scale, rh = (vy1 - vy0) * scale;
    ctx.fillStyle = 'rgba(91, 156, 245, 0.14)';
    ctx.fillRect(rx0, ry0, rw, rh);
    ctx.strokeStyle = '#7bb4ff';
    ctx.lineWidth = 1.5;
    ctx.strokeRect(rx0, ry0, rw, rh);
  }
}
