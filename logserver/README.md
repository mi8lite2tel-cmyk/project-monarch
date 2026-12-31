# Log server

Takes logs from the Monarch app, so that nobody has to pass them on by hand. A Cloudflare Worker with a KV store; the free plan is enough (1,000 logs a day, 1 GB). Logs delete themselves after 30 days. The server does not store the sender's network address.

## Start it

[Deploy to Cloudflare](https://deploy.cloudflare.com/?url=https://github.com/zaverty-arch/project-monarch/tree/main/logserver) copies this folder into your GitHub account, makes the store and asks for `READ_KEY`: a random password of at least 20 characters. Never put it into the app or this repository. After about 10 wrong keys a minute from one address the server stops answering. By hand:

```
npm install
npx wrangler secret put READ_KEY
npx wrangler deploy
```

## API

| Request | Who | Answer |
|---|---|---|
| `POST /v1/logs` | anyone | `201 {"id": "..."}` |
| `GET /v1/logs?after=<id>` | with the key | `200 {"logs": [{"id", "time", "build", "kind", "size", "packed"}]}`, oldest first |
| `GET /v1/logs/<id>` | with the key | the log as text |
| `DELETE /v1/logs/<id>` | with the key | `200` |

The key goes into `Authorization: Bearer <READ_KEY>`.

The body of the POST is the log, at most 4 MiB as sent, and its first line starts with `monarch: build `. Headers:

- `Content-Encoding: gzip` if it is packed, nothing if it is plain text
- `X-Monarch-Kind`: `crash` (sent by itself after the game broke off, also the default), `problem` (sent by itself, the game went on) or `manual` (the player pressed Log)

Errors are `{"error": "..."}`: 400 not a log, 413 too long, 415 other packing. Sending the same again does not help with these. After 429 (more than about 10 a minute from one address), 5xx or no connection, keep the log and try later.

The app must take out what says whose log it is **before** it sends: the server stores what it gets.

## The page

The address of the server shows the errors of each log in plain words to who types in `READ_KEY`. `public/problems.js` knows the lines of the log and what they mean.

## Read without the key

Who can use the Cloudflare account needs no `READ_KEY`: `read.py list`, `read.py get <id>` and `read.py delete <id>` ask Cloudflare's own API. While no `READ_KEY` is set, the server itself gives no logs out.

## Test

`npm install && npm test` runs the server on this computer.
