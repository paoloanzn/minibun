// A server and its client in one process, with pauses, large bodies and open connections.
const hash = (data) => new Bun.CryptoHasher("sha256").update(data).digest("hex").slice(0, 16);
const large = Buffer.alloc(4e6, "0123456789abcdef-");
const server = Bun.serve({
  port: 0,
  async fetch(request, server) {
    const { pathname } = new URL(request.url);
    if (pathname === "/socket") return server.upgrade(request) ? undefined : new Response("no", { status: 400 });
    if (pathname === "/large") return new Response(large);
    return Response.json({ pathname, body: hash(await request.arrayBuffer()) });
  },
  websocket: { message: (socket, message) => void socket.send("echo " + message) },
});
const url = `http://127.0.0.1:${server.port}`;
const socket = new WebSocket(url.replace("http", "ws") + "/socket");
await new Promise((resolve) => (socket.onopen = resolve));
for (let i = 0; i < 4; i++) {
  const replies = Array.from({ length: 50 }, (_, j) => fetch(`${url}/${i}/${j}`, { method: "POST", body: "b" + j }));
  console.log(hash((await Promise.all(replies.map(async (r) => (await r).text()))).join()));
  console.log(hash(await (await fetch(url + "/large")).arrayBuffer()));
  const reply = new Promise((resolve) => (socket.onmessage = (event) => resolve(event.data)));
  socket.send("message " + i);
  console.log(await reply);
  await Bun.sleep(i * 600);
}
process.exit(0);
