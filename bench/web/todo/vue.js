// The same todo app in Vue 3 (runtime-only build, render function, as a compiled single-file component would be).
import { createApp, ref, h } from 'vue';
createApp({ setup() {
  const items = ref([]), text = ref(''), saving = ref(false);
  const add = async (e) => {
    e.preventDefault(); const t = text.value.trim(); if (!t || saving.value) return; saving.value = true;
    try { const r = await fetch('/todos', { method: 'POST', body: JSON.stringify({ text: t }) });
      if (r.ok) { items.value.push({ id: Date.now(), text: t }); text.value = ''; } } finally { saving.value = false; }
  };
  return () => h('form', { onSubmit: add }, [
    h('input', { value: text.value, onInput: e => { text.value = e.target.value; } }),
    h('button', { disabled: saving.value || !text.value.trim() }, 'Add'),
    h('ul', items.value.map(x => h('li', { key: x.id }, [x.text, ' ', h('button', { type: 'button', onClick: () => { items.value = items.value.filter(y => y.id !== x.id); } }, 'Remove')])))]);
} }).mount('#app');
