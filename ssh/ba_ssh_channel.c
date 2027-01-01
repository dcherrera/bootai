/*
 * ba_ssh_channel.c — the connection protocol (RFC 4254), cut down: one "session" channel per
 * connection. "exec" runs one command through the config's exec callback and returns its
 * output and exit status; "shell" is a line REPL over the same callback (with a pty it echoes
 * and handles backspace / ^C / ^D). No forwarding, no subsystems, no X11, no agent.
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

static int run_command(ba_ssh *s, const char *cmd) {
    const char *trunc = "\r\n[output truncated]\r\n";
    ch_compact(s);
    size_t room = BA_SSH_CHAN_OUT_CAP - s->chan_len;
    size_t reserve = 32;
    size_t got = 0;
    int rc = 0;
    if (room > reserve) {
        rc = s->cfg->exec(s->cfg->ctx, cmd, (char *)s->chan_out + s->chan_len, room - reserve, &got);
        if (got > room - reserve) got = room - reserve;
        s->chan_len += got;
        if (got == room - reserve) ch_write_str(s, trunc);
    } else {
        ch_write_str(s, trunc);
        rc = 1;
    }
    if (rc == BA_SSH_EXEC_BLOCKED) ch_write_str(s, "command blocked (interactive)\r\n");
    ba_ssh_log(s, "ssh: exec ", cmd);
    return rc == 0 ? 0 : rc == BA_SSH_EXEC_BLOCKED ? 126 : (rc > 0 && rc < 256 ? rc : 1);
}

static void ch_finish(ba_ssh *s, int status) {
    s->ch_exit_status = status;
    s->ch_finish = 1;
}

static void shell_line(ba_ssh *s) {
    s->line[s->line_len] = 0;
    const char *c = s->line;
    while (*c == ' ') c++;
    if (!*c) {
        ch_write_str(s, PROMPT);
    } else if (ba_str_is((const uint8_t *)c, s->line_len - (size_t)(c - s->line), "exit") ||
               ba_str_is((const uint8_t *)c, s->line_len - (size_t)(c - s->line), "logout")) {
        ch_finish(s, 0);
    } else {
        run_command(s, c);
        ch_write_str(s, PROMPT);
    }
    s->line_len = 0;
}

static void shell_input(ba_ssh *s, const uint8_t *d, uint32_t n) {
    for (uint32_t i = 0; i < n && !s->ch_finish; i++) {
        uint8_t c = d[i];
        int after_cr = s->ch_last_cr;
        s->ch_last_cr = c == '\r';
        if (c == '\r' || c == '\n') {
            if (c == '\n' && after_cr) continue;           /* CR LF: one line end */
            if (s->ch_pty) ch_write_str(s, "\r\n");
            shell_line(s);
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
            char line[BA_SSH_CMD_MAX + 1];
            uint32_t k = 0;
            for (; k < cn && cmd[k]; k++) line[k] = (char)cmd[k];
            line[k] = 0;
            ok = 1;
            s->ch_mode = BA_CH_EXEC;
            if (want_reply) ch_send_u32_msg(s, SSH_MSG_CHANNEL_SUCCESS);
            want_reply = 0;
            ch_finish(s, run_command(s, line));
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

static void on_open(ba_ssh *s, ba_rd *r) {
    uint32_t tn;
    const uint8_t *type = ba_rd_str(r, &tn);
    uint32_t peer = ba_rd_u32(r), window = ba_rd_u32(r), maxpkt = ba_rd_u32(r);
    if (r->bad) { ba_ssh_disconnect(s, SSH_DISCONNECT_PROTOCOL_ERROR, "bad channel open"); return; }

    uint8_t b[64];
    ba_wr w;
    ba_wr_init(&w, b, sizeof(b));
    if (!ba_str_is(type, tn, "session") || s->ch_mode != BA_CH_NONE || maxpkt < 64) {
        ba_wr_u8(&w, SSH_MSG_CHANNEL_OPEN_FAILURE);
        ba_wr_u32(&w, peer);
        ba_wr_u32(&w, 1);            /* administratively prohibited */
        ba_wr_cstr(&w, "one session channel only");
        ba_wr_cstr(&w, "");
        ba_ssh_send_packet(s, b, w.len);
        return;
    }
    s->ch_mode = BA_CH_OPEN;
    s->ch_peer_id = peer;
    s->ch_peer_window = window;
    s->ch_peer_maxpkt = maxpkt;
    s->ch_my_window = BA_SSH_WINDOW;
    ba_wr_u8(&w, SSH_MSG_CHANNEL_OPEN_CONFIRMATION);
    ba_wr_u32(&w, peer);
    ba_wr_u32(&w, 0);                /* our channel id */
    ba_wr_u32(&w, BA_SSH_WINDOW);
    ba_wr_u32(&w, BA_SSH_CHAN_MAXPKT);
    ba_ssh_send_packet(s, b, w.len);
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
        s->ch_eof_in = 1;
        if (s->ch_mode == BA_CH_SHELL && !s->ch_finish) {
            if (s->line_len) shell_line(s);
            ch_finish(s, 0);
        }
        break;
    case SSH_MSG_CHANNEL_CLOSE:
        if (!s->ch_close_sent) { ch_send_u32_msg(s, SSH_MSG_CHANNEL_CLOSE); s->ch_close_sent = 1; }
        s->ch_mode = BA_CH_CLOSED;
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

void ba_ssh_channel_pump(ba_ssh *s) {
    if (s->ch_mode == BA_CH_NONE || s->ch_mode == BA_CH_CLOSED) return;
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
