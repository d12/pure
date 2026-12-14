// The todo app of docs/frontend-wasm.md (Download size) in React: an input, Add disabled while saving or empty,
// a list with remove buttons, one POST /todos per add.
import { useState } from 'react';
import { createRoot } from 'react-dom/client';
function App() {
  const [items, setItems] = useState([]); const [text, setText] = useState(''); const [saving, setSaving] = useState(false);
  const add = async (e) => {
    e.preventDefault(); const t = text.trim(); if (!t || saving) return; setSaving(true);
    try { const r = await fetch('/todos', { method: 'POST', body: JSON.stringify({ text: t }) });
      if (r.ok) { setItems(xs => [...xs, { id: Date.now(), text: t }]); setText(''); } } finally { setSaving(false); }
  };
  return <form onSubmit={add}>
    <input value={text} onChange={e => setText(e.target.value)} />
    <button disabled={saving || !text.trim()}>Add</button>
    <ul>{items.map(x => <li key={x.id}>{x.text} <button type="button" onClick={() => setItems(xs => xs.filter(y => y.id !== x.id))}>Remove</button></li>)}</ul>
  </form>;
}
createRoot(document.getElementById('app')).render(<App />);
