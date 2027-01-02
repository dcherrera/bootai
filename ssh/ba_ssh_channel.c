/*
 * ba_ssh_channel.c — the connection protocol (RFC 4254), cut down: one "session" channel per
 * connection. "exec" runs one command through the config's exec callback and returns its
 * output and exit status; "shell" is a line REPL over the same callback (with a pty it echoes
 * and handles backspace / ^C / ^D). Commands run from the pump, never from inside a packet, so
 * the app can hold them while it is busy. Beside the session, up to BA_SSH_MAX_FWD
 * "direct-tcpip" channels (ssh -L / -W) whose bytes go to the app's fwd callbacks.
 * No remote forwarding, no subsystems, no X11, no agent.
 */

#include "ssh/ba_ssh.h"
#include "ssh/ba_ssh_wire.h"

#define PROMPT "bootai> "

static void ch_send_u32_msg(ba_ssh *s, uint8_t type) {
    uint8_t b[8];
    b[0] = type;
    ba_put_be32(b + 1, s->ch_peer_id);
    ba_ssh_send_packet(s, b, 5);
}

static void ch_compact(ba_ssh *s) {
    size_t k = s->chan_len - s->chan_head;
    for (size_t i = 0; i < k; i++) s->chan_out[i] = s->chan_out[s->chan_head + i];
    s->chan_len = k;
    s->chan_head = 0;
}

/* Append to the channel output queue (the pump sends it within the client's window). */
static void ch_write(ba_ssh *s, const char *d, size_t n) {
    if (s->chan_head > 0 && BA_SSH_CHAN_OUT_CAP - s->chan_len < n) ch_compact(s);
    size_t room = BA_SSH_CHAN_OUT_CAP - s->chan_len;
    if (n > room) n = room;
    for (size_t i = 0; i < n; i++) s->chan_out[s->chan_len + i] = (uint8_t)d[i];
    s->chan_len += n;
}

static void ch_write_str(ba_ssh *s, const char *str) {
    size_t n = 0;
    while (str[n]) n++;
    ch_write(s, str, n);
}

/* Run cmd (or, with cmd NULL, finish a stdin command) with its output into the queue */
static int run_command(ba_ssh *s, const char *cmd) {
    const char *trunc = "\r\n[output truncated]\r\n";
    ch_compact(s);
    size_t room = BA_SSH_CHAN_OUT_CAP - s->chan_len;
    size_t reserve = 32;
    size_t got = 0;
    int rc = 0;
    if (room > reserve) {
        char *o = (char *)s->chan_out + s->chan_len;
        rc = cmd ? s->cfg->exec(s->cfg->ctx, cmd, o, room - reserve, &got)
                 : s->cfg->stdin_end(s->cfg->ctx, o, room - reserve, &got);
        if (got > room - reserve) got = room - reserve;
        s->chan_len += got;
        if (got == room - reserve) ch_write_str(s, trunc);
    } else {
        ch_write_str(s, trunc);
        rc = 1;
    }
    if (rc == BA_SSH_EXEC_BLOCKED) ch_write_str(s, "command blocked (interactive)\r\n");
    if (cmd) ba_ssh_log(s, "ssh: exec ", cmd);
    if (rc == BA_SSH_EXEC_STDIN) {
        if (cmd && s->ch_mode == BA_CH_EXEC && s->cfg->stdin_data && s->cfg->stdin_end) {
            s->ch_stdin = 1;
            return BA_SSH_EXEC_STDIN;
        }
        rc = 1;                              /* no stdin in a shell, or no callbacks */
    }
    return rc == 0 ? 0 : rc == BA_SSH_EXEC_BLOCKED ? 126 : (rc > 0 && rc < 256 ? rc : 1);
}

static void ch_finish(ba_ssh *s, int status) {
    s->ch_exit_status = status;
    s->ch_finish = 1;
}

/* A line is complete: an empty one re-prompts, exit/logout ends the shell, anything else
 * becomes the pending command (moved to the start of s->line). */
static void shell_line(ba_ssh *s) {
    s->line[s->line_len] = 0;
    size_t k = 0;
    while (s->line[k] == ' ') k++;
    size_t n = s->line_len - k;
    const uint8_t *c = (const uint8_t *)s->line + k;
    if (!n) {
        ch_write_str(s, PROMPT);
    } else if (ba_str_is(c, n, "exit") || ba_str_is(c, n, "logout")) {
        ch_finish(s, 0);
    } else {
        for (size_t i = 0; i <= n; i++) s->line[i] = s->line[k + i];
        s->line_len = n;
        s->cmd_pending = 1;
        return;
    }
    s->line_len = 0;
}

/* Input after a line that became a command waits in sh_rest until the command has run. */
static void shell_input(ba_ssh *s, const uint8_t *d, uint32_t n) {
    for (uint32_t i = 0; i < n && !s->ch_finish; i++) {
        uint8_t c = d[i];
        int after_cr = s->ch_last_cr;
        s->ch_last_cr = c == '\r';
        if (c == '\r' || c == '\n') {
            if (c == '\n' && after_cr) continue;           /* CR LF: one line end */
            if (s->ch_pty) ch_write_str(s, "\r\n");
            shell_line(s);
            if (s->cmd_pending) {
                size_t rest = n - i - 1;
                if (rest > sizeof(s->sh_rest)) rest = sizeof(s->sh_rest);
                for (size_t j = 0; j < rest; j++) s->sh_rest[j] = d[i + 1 + j];
                s->sh_rest_len = rest;
                return;
            }
        } else if (s->ch_pty && (c == 0x7f || c == 0x08)) {
            if (s->line_len) { s->line_len--; ch_write_str(s, "\b \b"); }
        } else if (s->ch_pty && c == 0x03) {
            s->line_len = 0;
            ch_write_str(s, "^C\r\n" PROMPT);
        } else if (s->ch_pty && c == 0x04) {
            if (!s->line_len) ch_finish(s, 0);
        } else if (c >= 0x20 && c < 0x7f) {
            if (s->line_len < BA_SSH_CMD_MAX) {
                s->line[s->line_len++] = (char)c;
                if (s->ch_pty) ch_write(s, (const char *)&c, 1);
            }
        }
    }
}

static void on_request(ba_ssh *s, ba_rd *r) {
    uint32_t tn;
    const uint8_t *type = ba_rd_str(r, &tn);
    uint8_t want_reply = ba_rd_u8(r);
    int ok = 0;
    if (r->bad) { ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "bad channel request"); return; }

    int idle = s->ch_mode == BA_CH_OPEN;
    if (ba_str_is(type, tn, "exec") && idle) {
        uint32_t cn;
        const uint8_t *cmd = ba_rd_str(r, &cn);
        if (!r->bad && cn > 0 && cn <= BA_SSH_CMD_MAX) {
            uint32_t k = 0;
            for (; k < cn && cmd[k]; k++) s->line[k] = (char)cmd[k];
            s->line[k] = 0;
            s->line_len = k;
            s->cmd_pending = 1;            /* runs from the pump */
            ok = 1;
            s->ch_mode = BA_CH_EXEC;
        }
    } else if (ba_str_is(type, tn, "shell") && idle) {
        ok = 1;
        s->ch_mode = BA_CH_SHELL;
        ch_write_str(s, "BootAI SSH. Commands as at the REPL; exit to leave.\r\n" PROMPT);
    } else if (ba_str_is(type, tn, "pty-req") && idle) {
        ok = 1;
        s->ch_pty = 1;
    } else if (ba_str_is(type, tn, "env") || ba_str_is(type, tn, "window-change") ||
               ba_str_is(type, tn, "signal")) {
        ok = 1;                      /* accepted, nothing to do */
    }
    if (want_reply) ch_send_u32_msg(s, ok ? SSH_MSG_CHANNEL_SUCCESS : SSH_MSG_CHANNEL_FAILURE);
}

static void open_failure(ba_ssh *s, uint32_t peer, uint32_t code, const char *why) {
    uint8_t b[96];
    ba_wr w;
    ba_wr_init(&w, b, sizeof(b));
    ba_wr_u8(&w, SSH_MSG_CHANNEL_OPEN_FAILURE);
    ba_wr_u32(&w, peer);
    ba_wr_u32(&w, code);
    ba_wr_cstr(&w, why);
    ba_wr_cstr(&w, "");
    ba_ssh_send_packet(s, b, w.len);
}

static void open_confirm(ba_ssh *s, uint32_t peer, uint32_t mine, uint32_t window) {
    uint8_t b[24];
    b[0] = SSH_MSG_CHANNEL_OPEN_CONFIRMATION;
    ba_put_be32(b + 1, peer);
    ba_put_be32(b + 5, mine);
    ba_put_be32(b + 9, window);
    ba_put_be32(b + 13, BA_SSH_CHAN_MAXPKT);
    ba_ssh_send_packet(s, b, 17);
}

/* direct-tcpip: host, port, originator address, originator port (RFC 4254 §7.2) */
static void open_fwd(ba_ssh *s, ba_rd *r, uint32_t peer, uint32_t window, uint32_t maxpkt) {
    if (!s->cfg->fwd_open) { open_failure(s, peer, 1, "forwarding is off"); return; }
    uint32_t hn, on;
    const uint8_t *host = ba_rd_str(r, &hn);
    uint32_t port = ba_rd_u32(r);
    ba_rd_str(r, &on);
    ba_rd_u32(r);
    if (!ba_rd_done(r)) { ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "bad direct-tcpip open"); return; }
    int ch = -1;
    for (int i = 0; i < BA_SSH_MAX_FWD; i++)
        if (s->fwd[i].state == BA_FWD_FREE) { ch = i; break; }
    if (ch < 0) { open_failure(s, peer, 4, "too many forwarded channels"); return; }
    char h[256];
    if (hn >= sizeof(h) || maxpkt < 64) { open_failure(s, peer, 1, "bad forward"); return; }
    for (uint32_t i = 0; i < hn; i++) {
        if (!host[i]) { open_failure(s, peer, 1, "bad forward"); return; }
        h[i] = (char)host[i];
    }
    h[hn] = 0;
    uint32_t mine = s->cfg->fwd_open(s, ch, h, port);
    if (!mine) {
        ba_ssh_log(s, "ssh: forward refused to ", h);
        open_failure(s, peer, 2, "connect failed");
        return;
    }
    ba_ssh_fwd *f = &s->fwd[ch];
    f->state = BA_FWD_OPEN;
    f->eof_sent = 0;
    f->close_wanted = 0;
    f->peer_id = peer;
    f->peer_window = window;
    f->peer_maxpkt = maxpkt;
    f->my_window = mine;
    open_confirm(s, peer, BA_SSH_FWD_ID0 + (uint32_t)ch, mine);
}

static void on_open(ba_ssh *s, ba_rd *r) {
    uint32_t tn;
    const uint8_t *type = ba_rd_str(r, &tn);
    uint32_t peer = ba_rd_u32(r), window = ba_rd_u32(r), maxpkt = ba_rd_u32(r);
    if (r->bad) { ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "bad channel open"); return; }

    if (ba_str_is(type, tn, "direct-tcpip")) { open_fwd(s, r, peer, window, maxpkt); return; }
    if (!ba_str_is(type, tn, "session") || s->ch_mode != BA_CH_NONE || maxpkt < 64) {
        open_failure(s, peer, 1, "one session channel only");   /* administratively prohibited */
        return;
    }
    s->ch_mode = BA_CH_OPEN;
    s->ch_peer_id = peer;
    s->ch_peer_window = window;
    s->ch_peer_maxpkt = maxpkt;
    s->ch_my_window = BA_SSH_WINDOW;
    open_confirm(s, peer, 0, BA_SSH_WINDOW);
}

static void on_data(ba_ssh *s, ba_rd *r) {
    uint32_t n;
    const uint8_t *d = ba_rd_str(r, &n);
    if (!ba_rd_done(r) || n > s->ch_my_window || n > BA_SSH_CHAN_MAXPKT) {
        ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "channel data over window");
        return;
    }
    s->ch_my_window -= n;
    if (s->ch_my_window < BA_SSH_WINDOW / 2) {
        uint8_t b[12];
        b[0] = SSH_MSG_CHANNEL_WINDOW_ADJUST;
        ba_put_be32(b + 1, s->ch_peer_id);
        ba_put_be32(b + 5, BA_SSH_WINDOW - s->ch_my_window);
        s->ch_my_window = BA_SSH_WINDOW;
        ba_ssh_send_packet(s, b, 9);
    }
    if (s->ch_mode == BA_CH_SHELL) shell_input(s, d, n);
    else if (s->ch_stdin && !s->ch_eof_in && n) s->cfg->stdin_data(s->cfg->ctx, d, n);
}

static void fwd_send_close(ba_ssh *s, ba_ssh_fwd *f) {
    uint8_t b[8];
    b[0] = SSH_MSG_CHANNEL_EOF;
    ba_put_be32(b + 1, f->peer_id);
    if (!f->eof_sent && ba_ssh_send_packet(s, b, 5) != 0) return;
    f->eof_sent = 1;
    b[0] = SSH_MSG_CHANNEL_CLOSE;
    if (ba_ssh_send_packet(s, b, 5) != 0) return;
    f->close_wanted = 0;
    f->state = BA_FWD_CLOSING;
}

static void fwd_packet(ba_ssh *s, uint8_t t, int ch, ba_rd *r) {
    ba_ssh_fwd *f = &s->fwd[ch];
    if (f->state == BA_FWD_FREE) {
        ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "no such channel");
        return;
    }
    switch (t) {
    case SSH_MSG_CHANNEL_WINDOW_ADJUST: {
        uint64_t w = (uint64_t)f->peer_window + ba_rd_u32(r);
        f->peer_window = w > 0xffffffffu ? 0xffffffffu : (uint32_t)w;
        break;
    }
    case SSH_MSG_CHANNEL_DATA: {
        uint32_t n;
        const uint8_t *d = ba_rd_str(r, &n);
        if (!ba_rd_done(r) || n > f->my_window || n > BA_SSH_CHAN_MAXPKT) {
            ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "channel data over window");
            return;
        }
        f->my_window -= n;
        if (f->state == BA_FWD_OPEN && !f->close_wanted && n) s->cfg->fwd_data(s, ch, d, n);
        break;
    }
    case SSH_MSG_CHANNEL_EOF:
        if (f->state == BA_FWD_OPEN && !f->close_wanted) s->cfg->fwd_end(s, ch, 1);
        break;
    case SSH_MSG_CHANNEL_CLOSE: {
        int tell = f->state == BA_FWD_OPEN && !f->close_wanted;
        if (f->state == BA_FWD_OPEN) {
            uint8_t b[8];
            b[0] = SSH_MSG_CHANNEL_CLOSE;
            ba_put_be32(b + 1, f->peer_id);
            ba_ssh_send_packet(s, b, 5);
        }
        f->state = BA_FWD_FREE;
        f->close_wanted = 0;
        if (tell) s->cfg->fwd_end(s, ch, 0);
        break;
    }
    case SSH_MSG_CHANNEL_REQUEST: {
        uint32_t nn;
        ba_rd_str(r, &nn);
        if (ba_rd_u8(r)) {
            uint8_t b[8];
            b[0] = SSH_MSG_CHANNEL_FAILURE;
            ba_put_be32(b + 1, f->peer_id);
            ba_ssh_send_packet(s, b, 5);
        }
        break;
    }
    default:
        break;
    }
}

void ba_ssh_channel_packet(ba_ssh *s, const uint8_t *p, size_t n) {
    ba_rd r;
    ba_rd_init(&r, p, n);
    uint8_t t = ba_rd_u8(&r);

    if (t == SSH_MSG_GLOBAL_REQUEST) {       /* keepalive, no-more-sessions, ...: none supported */
        uint32_t nn;
        ba_rd_str(&r, &nn);
        uint8_t want = ba_rd_u8(&r);
        if (want) { uint8_t f = SSH_MSG_REQUEST_FAILURE; ba_ssh_send_packet(s, &f, 1); }
        return;
    }
    if (t == SSH_MSG_CHANNEL_OPEN) { on_open(s, &r); return; }

    uint32_t id = ba_rd_u32(&r);
    if (!r.bad && id >= BA_SSH_FWD_ID0 && id < BA_SSH_FWD_ID0 + BA_SSH_MAX_FWD) {
        fwd_packet(s, t, (int)(id - BA_SSH_FWD_ID0), &r);
        return;
    }
    if (r.bad || id != 0 || s->ch_mode == BA_CH_NONE) {
        ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "no such channel");
        return;
    }
    if (s->ch_mode == BA_CH_CLOSED) return;   /* after our CLOSE: drain the peer's last messages */

    switch (t) {
    case SSH_MSG_CHANNEL_WINDOW_ADJUST: {
        uint32_t add = ba_rd_u32(&r);
        uint64_t w = (uint64_t)s->ch_peer_window + add;
        s->ch_peer_window = w > 0xffffffffu ? 0xffffffffu : (uint32_t)w;
        break;
    }
    case SSH_MSG_CHANNEL_DATA:
        on_data(s, &r);
        break;
    case SSH_MSG_CHANNEL_EXTENDED_DATA:
        break;
    case SSH_MSG_CHANNEL_EOF:
        s->ch_eof_in = 1;                    /* a shell ends once its input has run (the pump) */
        break;
    case SSH_MSG_CHANNEL_CLOSE:
        if (!s->ch_close_sent) { ch_send_u32_msg(s, SSH_MSG_CHANNEL_CLOSE); s->ch_close_sent = 1; }
        s->ch_mode = BA_CH_CLOSED;
        s->cmd_pending = 0;
        s->want_close = 1;          /* one session per connection: done once CLOSE is out */
        s->state = BA_SSH_CLOSED;
        s->close_reason = "channel closed";
        break;
    case SSH_MSG_CHANNEL_REQUEST:
        on_request(s, &r);
        break;
    default:
        break;                       /* SUCCESS / FAILURE replies to requests we never send */
    }
}

/* Run the pending command once the previous output has gone out, then the shell input that
 * waited behind it; a shell ends at the client's EOF once nothing is left to run. */
static void run_pending(ba_ssh *s) {
    static uint8_t rest[BA_SSH_CHAN_MAXPKT];
    if (s->hold || s->chan_len != s->chan_head) return;
    if (s->cmd_pending) {
        s->cmd_pending = 0;
        s->line_len = 0;
        if (s->ch_mode == BA_CH_EXEC) {
            int st = run_command(s, s->line);
            if (st != BA_SSH_EXEC_STDIN) ch_finish(s, st);
            return;
        }
        if (s->ch_mode != BA_CH_SHELL) return;
        run_command(s, s->line);
        ch_write_str(s, PROMPT);
    }
    if (s->ch_stdin && s->ch_eof_in && !s->ch_finish) {
        s->ch_stdin = 0;
        ch_finish(s, run_command(s, 0));
        return;
    }
    if (s->ch_mode != BA_CH_SHELL) return;
    while (!s->cmd_pending && s->sh_rest_len && !s->ch_finish) {
        size_t n = s->sh_rest_len;
        for (size_t i = 0; i < n; i++) rest[i] = s->sh_rest[i];
        s->sh_rest_len = 0;
        shell_input(s, rest, (uint32_t)n);
    }
    if (!s->cmd_pending && s->ch_eof_in && !s->ch_finish) {
        if (s->line_len) shell_line(s);
        if (!s->cmd_pending) ch_finish(s, 0);
    }
}

void ba_ssh_channel_pump(ba_ssh *s) {
    for (int i = 0; i < BA_SSH_MAX_FWD; i++)
        if (s->fwd[i].close_wanted && ba_ssh_out_free(s) > 1024) fwd_send_close(s, &s->fwd[i]);
    if (s->ch_mode == BA_CH_NONE || s->ch_mode == BA_CH_CLOSED) return;
    run_pending(s);
    uint32_t maxpkt = s->ch_peer_maxpkt < 16384 ? s->ch_peer_maxpkt : 16384;
    static uint8_t b[16384 + 16];
    while (s->chan_len > s->chan_head && s->ch_peer_window > 0 &&
           ba_ssh_out_free(s) > BA_SSH_OUT_CAP / 2) {
        size_t k = s->chan_len - s->chan_head;
        if (k > s->ch_peer_window) k = s->ch_peer_window;
        if (k > maxpkt - 9) k = maxpkt - 9;
        b[0] = SSH_MSG_CHANNEL_DATA;
        ba_put_be32(b + 1, s->ch_peer_id);
        ba_put_be32(b + 5, (uint32_t)k);
        for (size_t i = 0; i < k; i++) b[9 + i] = s->chan_out[s->chan_head + i];
        if (ba_ssh_send_packet(s, b, 9 + k) != 0) return;
        s->chan_head += k;
        s->ch_peer_window -= (uint32_t)k;
    }
    if (s->chan_head == s->chan_len) s->chan_head = s->chan_len = 0;
    run_pending(s);                          /* its output goes out on the next pump */
    if (s->ch_finish && s->chan_len == 0 && !s->ch_close_sent && ba_ssh_out_free(s) > 1024) {
        uint8_t m[64];
        ba_wr w;
        ba_wr_init(&w, m, sizeof(m));
        ba_wr_u8(&w, SSH_MSG_CHANNEL_REQUEST);
        ba_wr_u32(&w, s->ch_peer_id);
        ba_wr_cstr(&w, "exit-status");
        ba_wr_u8(&w, 0);
        ba_wr_u32(&w, (uint32_t)s->ch_exit_status);
        ba_ssh_send_packet(s, m, w.len);
        ch_send_u32_msg(s, SSH_MSG_CHANNEL_EOF);
        ch_send_u32_msg(s, SSH_MSG_CHANNEL_CLOSE);
        s->ch_close_sent = 1;
    }
}

/* ---- direct-tcpip, the app's side ---- */

size_t ba_ssh_fwd_send(ba_ssh *s, int ch, const uint8_t *d, size_t n) {
    static uint8_t b[16384 + 16];
    if (ch < 0 || ch >= BA_SSH_MAX_FWD || s->state != BA_SSH_CONNECTED) return 0;
    ba_ssh_fwd *f = &s->fwd[ch];
    if (f->state != BA_FWD_OPEN || f->close_wanted) return 0;
    uint32_t maxpkt = f->peer_maxpkt < 16384 ? f->peer_maxpkt : 16384;
    size_t sent = 0;
    while (sent < n && f->peer_window > 0 && ba_ssh_out_free(s) > BA_SSH_OUT_CAP / 4) {
        size_t k = n - sent;
        if (k > f->peer_window) k = f->peer_window;
        if (k > maxpkt - 9) k = maxpkt - 9;
        b[0] = SSH_MSG_CHANNEL_DATA;
        ba_put_be32(b + 1, f->peer_id);
        ba_put_be32(b + 5, (uint32_t)k);
        for (size_t i = 0; i < k; i++) b[9 + i] = d[sent + i];
        if (ba_ssh_send_packet(s, b, 9 + k) != 0) break;
        sent += k;
        f->peer_window -= (uint32_t)k;
    }
    return sent;
}

void ba_ssh_fwd_window(ba_ssh *s, int ch, uint32_t n) {
    if (ch < 0 || ch >= BA_SSH_MAX_FWD || s->state != BA_SSH_CONNECTED || !n) return;
    ba_ssh_fwd *f = &s->fwd[ch];
    if (f->state != BA_FWD_OPEN) return;
    uint8_t b[12];
    b[0] = SSH_MSG_CHANNEL_WINDOW_ADJUST;
    ba_put_be32(b + 1, f->peer_id);
    ba_put_be32(b + 5, n);
    if (ba_ssh_send_packet(s, b, 9) == 0) f->my_window += n;
}

void ba_ssh_fwd_close(ba_ssh *s, int ch) {
    if (ch < 0 || ch >= BA_SSH_MAX_FWD) return;
    ba_ssh_fwd *f = &s->fwd[ch];
    if (f->state != BA_FWD_OPEN) return;
    f->close_wanted = 1;
    if (s->state == BA_SSH_CONNECTED && ba_ssh_out_free(s) > 1024) fwd_send_close(s, f);
}
