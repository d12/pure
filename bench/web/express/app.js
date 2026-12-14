// The JSON endpoint of bench/vsruby (docs/vs-ruby.md) in Express over SQLite (node:sqlite): GET / is a constant
// hello world, GET /users/ID reads one row and answers it as JSON. WORKERS processes through node:cluster.
// usage: node app.js PORT DB WORKERS
const cluster = require('node:cluster');
const [port, path, workers] = [process.argv[2], process.argv[3], +process.argv[4]];
if (cluster.isPrimary && workers > 1) { for (let i = 0; i < workers; i++) cluster.fork(); }
else {
  const { DatabaseSync } = require('node:sqlite');
  const express = require('express');
  const db = new DatabaseSync(path, { readOnly: true });
  const q = db.prepare('SELECT id, name, email, created FROM users WHERE id = ?');
  const app = express();
  app.set('etag', false); app.set('x-powered-by', false);
  app.get('/', (req, res) => res.send('Hello, world!'));
  app.get('/users/:id', (req, res) => { const u = q.get(+req.params.id); u ? res.json(u) : res.status(404).json({ error: 'not found' }); });
  app.listen(+port);
}
