"use strict";

(() => {
  const reduced = matchMedia("(prefers-reduced-motion: reduce)");
  if (reduced.matches || typeof Cube === "undefined") return;

  const mark = document.getElementById("mark");
  const outline = mark.querySelector("path");
  const [left, right] = Array.from(mark.querySelectorAll("use"), face => face.transform.baseVal.getItem(0).matrix);
  const project = ([x, y, z]) => [left.a * x - right.a * z, left.b * x - left.d * y - right.b * z];
  const det = ([x, y], [u, v]) => x * v - y * u;
  const dot = (a, b) => a[0]*b[0] + a[1]*b[1] + a[2]*b[2];
  const add = (a, b, scale) => a.map((n, i) => n + scale * b[i]);
  const { axes } = Cube;

  // Carry both local axes with each printed fragment. A center stays in
  // the same slot during a turn, but the lettering on it rotates too.
  const tiles = Cube.slots.filter(s => s.face === "F" || s.face === "R").map(({ face, pos, normal }) => {
    const across = face === "F" ? axes.R : axes.B;
    return {
      glyph: face === "F" ? "lu" : "thr",
      x: -300 - 200 * dot(pos, across), y: -300 + 200 * pos[1],
      center: add(pos.map(n => n * 200), normal, 100), across, down: axes.D,
    };
  });

  function rotate(axis, angle) {
    const i = axis.findIndex(Boolean), j = (i + 1) % 3, k = (i + 2) % 3;
    const c = Math.cos(angle), s = axis[i] * Math.sin(angle);
    return v => {
      const out = v.slice();
      out[j] = c * v[j] - s * v[k];
      out[k] = s * v[j] + c * v[k];
      return out;
    };
  }

  // Build the solve backwards from the intact mark. Every frame is an
  // absolute pose, so slow displays can skip frames without losing a turn.
  const moves = ["U", "R'", "F", "L", "D'", "R", "U'", "F'", "R"];
  let state = tiles;
  const steps = moves.map((move, index) => {
    const axis = axes[move[0]];
    const angle = move.endsWith("'") ? Math.PI / 2 : -Math.PI / 2;
    const back = rotate(axis, -angle);
    const moving = [], fixed = [];
    for (const tile of state) {
      if (dot(tile.center, axis) > 100) {
        moving.push({ ...tile, center: back(tile.center), across: back(tile.across), down: back(tile.down) });
      } else fixed.push(tile);
    }
    state = fixed.concat(moving);
    return { axis, angle, moving, fixed, duration: index === 0 ? 230 : 115 };
  }).reverse();

  function lettering(pieces, transform) {
    let html = "";
    for (const tile of pieces) {
      const u = transform(tile.across), v = transform(tile.down);
      if (det(u, v) <= 0) continue;
      const matrix = [u, v, transform(tile.center)].join();
      html += `<g transform="matrix(${matrix})" clip-path="url(#tile)">` +
        `<use href="#${tile.glyph}" x="${tile.x}" y="${tile.y}"/></g>`;
    }
    return html;
  }

  // During a turn there are only two opaque blocks. Paint the nearer one
  // last, and trace just the original outer ridges, never the slice grid.
  function block(axis, from, to, transform, pieces) {
    const low = [-300, -300, -300], high = [300, 300, 300];
    const i = axis.findIndex(Boolean);
    low[i] = axis[i] > 0 ? from : -to;
    high[i] = axis[i] > 0 ? to : -from;
    // The projected silhouette is a hexagon around the nearest corner.
    // Its six edges plus the three spokes give exactly the visible ridges.
    const basis = [axes.R, axes.U, axes.F];
    const vectors = basis.map(transform);
    const near = vectors.map((_, n) =>
      det(vectors[(n + 1) % 3], vectors[(n + 2) % 3]) < 0 ? high[n] : low[n]);
    const flip = (p, n) => add(p, basis[n], high[n] + low[n] - 2 * p[n]);
    const rim = [];
    let edges = "";
    function line(a, b) {
      if (Math.abs(a[i]) === 100 && Math.abs(b[i]) === 100) return;
      edges += "M" + transform(a) + "L" + transform(b);
    }
    for (let n = 0; n < 3; n++) {
      const first = flip(near, n);
      rim.push(first, flip(first, (n + 1) % 3));
      line(near, first);
    }
    rim.forEach((point, n) => line(point, rim[(n + 1) % 6]));
    const surface = "M" + rim.map(transform).join("L") + "Z";
    const ink = lettering(pieces, transform);
    return { surface, html: `<path fill="black" d="${surface}"/>` + ink +
      `<path fill="none" stroke="white" stroke-linecap="round" d="${edges}"/>` };
  }

  const drawing = document.createElementNS(mark.namespaceURI, "g");
  drawing.id = "solving";
  drawing.setAttribute("fill", "white");
  drawing.setAttribute("stroke-width", outline.getAttribute("stroke-width"));
  mark.replaceWith(drawing);
  function draw({ axis, angle, moving, fixed }, t) {
    const turn = rotate(axis, angle * t);
    const slice = block(axis, 100, 300, v => project(turn(v)), moving);
    const rest = block(axis, -300, 100, project, fixed);
    // Outline the union first so exposed corners have a continuous
    // silhouette without drawing a seam where the two blocks touch.
    const border = `<path fill="none" stroke="white" stroke-linejoin="round" d="${slice.surface}${rest.surface}"/>`;
    drawing.innerHTML = border + (axis.includes(1) ? rest.html + slice.html : slice.html + rest.html);
  }

  let start;
  function frame(now) {
    start ??= now;
    let elapsed = now - start - 180;
    for (const step of steps) {
      if (elapsed < step.duration && !reduced.matches) {
        const t = Math.max(0, elapsed / step.duration);
        if (elapsed > 0) draw(step, t * t * (3 - 2 * t));
        requestAnimationFrame(frame);
        return;
      }
      elapsed -= step.duration;
    }
    drawing.replaceWith(mark);
  }
  draw(steps[0], 0);
  requestAnimationFrame(frame);
})();
