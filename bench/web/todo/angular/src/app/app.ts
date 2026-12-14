// The todo app of docs/frontend-wasm.md (Download size) in Angular: zoneless, signals, no HttpClient (fetch).
import { Component, signal } from '@angular/core';

@Component({
  selector: 'app-root',
  template: `<form (submit)="add($event)">
    <input [value]="text()" (input)="text.set($any($event.target).value)" />
    <button [disabled]="saving() || !text().trim()">Add</button>
    <ul>@for (x of items(); track x.id) {<li>{{ x.text }} <button type="button" (click)="remove(x.id)">Remove</button></li>}</ul>
  </form>`,
})
export class App {
  items = signal<{ id: number; text: string }[]>([]); text = signal(''); saving = signal(false);
  async add(e: Event) {
    e.preventDefault(); const t = this.text().trim(); if (!t || this.saving()) return; this.saving.set(true);
    try { const r = await fetch('/todos', { method: 'POST', body: JSON.stringify({ text: t }) });
      if (r.ok) { this.items.update(xs => [...xs, { id: Date.now(), text: t }]); this.text.set(''); } } finally { this.saving.set(false); }
  }
  remove(id: number) { this.items.update(xs => xs.filter(y => y.id !== id)); }
}
