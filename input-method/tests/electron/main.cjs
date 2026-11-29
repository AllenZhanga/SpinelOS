const { app, BrowserWindow, Menu, session, protocol, clipboard } = require('electron');
const net = require('node:net');
const path = require('node:path');
const fs = require('node:fs');

const socketIndex = process.argv.indexOf('--socket');
const socketPath = socketIndex >= 0 ? process.argv[socketIndex + 1] : '';
if (!socketPath || !process.env.XDG_RUNTIME_DIR) process.exit(2);
protocol.registerSchemesAsPrivileged([{ scheme: 'spinel-ime-test', privileges: { standard: true, secure: true } }]);
let window, server;
app.whenReady().then(async () => {
  console.log('IME probe runtime:', JSON.stringify(process.versions));
  session.defaultSession.webRequest.onBeforeRequest(
    { urls: ['http://*/*', 'https://*/*', 'ws://*/*', 'wss://*/*'] },
    (_details, callback) => callback({ cancel: true }));
  Menu.setApplicationMenu(null);
  protocol.handle('spinel-ime-test', request => {
    const url = new URL(request.url);
    const file = { '/index.html': ['index.html', 'text/html'], '/renderer.js': ['renderer.js', 'text/javascript'] }[url.pathname];
    if (url.host !== 'probe' || !file) return new Response('', { status: 404 });
    return new Response(fs.readFileSync(path.join(__dirname, file[0])), { headers: { 'content-type': file[1] } });
  });
  window = new BrowserWindow({ width: 760, height: 520, show: false,
    webPreferences: { nodeIntegration: false, contextIsolation: true, sandbox: true } });
  await window.loadURL('spinel-ime-test://probe/index.html');
  window.show();
  window.focus();
  server = net.createServer(connection => {
    connection.setTimeout(2000, () => connection.destroy());
    let input = '';
    connection.on('data', async chunk => {
      input += chunk.toString('utf8');
      if (input.length > 128) return connection.destroy();
      if (!input.includes('\n')) return;
      connection.removeAllListeners('data');
      const command = input.split('\n')[0];
      try {
        if (command === 'clipboard') {
          clipboard.writeText('粘贴🙂');
          connection.end('OK\n');
          return;
        }
        if (command === 'quit') {
          connection.end('OK\n', () => app.quit());
          return;
        }
        const result = await window.webContents.executeJavaScript(`window.probe(${JSON.stringify(command)})`);
        connection.end(String(result) + '\n');
      } catch (error) { console.error(error); connection.end('ERROR\n'); }
    });
    connection.on('error', () => {});
  });
  server.on('error', error => { console.error(error); app.exit(1); });
  server.listen(socketPath);
}).catch(error => { console.error(error); app.exit(1); });
app.on('window-all-closed', () => app.quit());
app.on('before-quit', () => { if (server) server.close(); });
