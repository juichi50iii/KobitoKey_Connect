/*
 * KobitoKey Connect over USB.
 *
 * The browser on a Mac (and on Windows) refuses to open a Bluetooth link to
 * a keyboard the system already uses as a keyboard ("Unsupported device"),
 * so the settings page also talks to the keyboard as a USB serial port
 * (Web Serial). The requests and answers are the same as on Bluetooth (see
 * kobitokey_connect.c); here each one is framed as
 *
 *     [0xA5][length lo][length hi][bytes...]
 *
 * A byte that is not 0xA5 where a frame should start is dropped, so a page
 * that gave up halfway lines up again on its next request.
 *
 * The snippet kobitokey-connect-usb puts the USB serial port in place and
 * points the "kobitokey,connect-uart" chosen at it.
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/ring_buffer.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/spinlock.h>
#include <string.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(kobitokey_connect_usb, CONFIG_ZMK_LOG_LEVEL);

#define KC_SYNC 0xA5
#define KC_REQ_MAX 64
#define KC_ANS_MAX 512

uint16_t kobitokey_connect_handle(const uint8_t *req, uint16_t len, uint8_t *out, uint16_t out_max);

static const struct device *const uart_dev = DEVICE_DT_GET(DT_CHOSEN(kobitokey_connect_uart));

RING_BUF_DECLARE(rx_ring, 256);
RING_BUF_DECLARE(tx_ring, KC_ANS_MAX + 16);

/* ---------- reading requests (work queue) ---------- */

static uint8_t req[KC_REQ_MAX];
static uint16_t req_len, req_got;
static uint8_t state; /* 0 sync, 1 len lo, 2 len hi, 3 body */
static uint8_t ans[KC_ANS_MAX + 3];

/* V163: 返事と、頼まれていない知らせ(kobitokey_watch.c)の2か所から積むので、積むときは鍵をかける
 * (箱が混ざらないように、1つの箱は丸ごと積むか、積まない) */
static struct k_spinlock tx_lock;

static void answer(void) {
    uint16_t n = kobitokey_connect_handle(req, req_len, ans + 3, KC_ANS_MAX);
    ans[0] = KC_SYNC;
    sys_put_le16(n, ans + 1);
    k_spinlock_key_t key = k_spin_lock(&tx_lock);
    uint32_t put = ring_buf_put(&tx_ring, ans, n + 3);
    k_spin_unlock(&tx_lock, key);
    if (put < n + 3) {
        LOG_WRN("answer cut short (%d of %d)", put, n + 3);
    }
    uart_irq_tx_enable(uart_dev);
}

/* V163: 頼まれていない知らせを1つ送る。入りきらないときは捨てる(返事の邪魔をしない) */
void kobitokey_connect_usb_event(const uint8_t *b, uint16_t n) {
    uint8_t f[3 + 8];
    if (n > sizeof(f) - 3) {
        return;
    }
    f[0] = KC_SYNC;
    sys_put_le16(n, f + 1);
    memcpy(f + 3, b, n);
    k_spinlock_key_t key = k_spin_lock(&tx_lock);
    bool ok = ring_buf_space_get(&tx_ring) >= n + 3U;
    if (ok) {
        ring_buf_put(&tx_ring, f, n + 3);
    }
    k_spin_unlock(&tx_lock, key);
    if (ok) {
        uart_irq_tx_enable(uart_dev);
    }
}

/* V153: a request cut short (the page closed, the cable came out, stray bytes)
 * used to leave this waiting for the rest of its body, eating every later
 * request as that body: the keyboard looked silent until a reboot (the power
 * switch does not reboot it while USB powers it). The page sends a request in
 * one go, so a gap this long inside one means it was cut: start over. */
#define KC_GAP_MS 100
static uint32_t last_rx_ms; /* when bytes last came in (set in the interrupt) */
static atomic_t rx_gap;     /* bytes came in after a gap */

static void rx_work_fn(struct k_work *work) {
    uint8_t c;
    if (atomic_clear(&rx_gap) && state != 0) {
        LOG_WRN("dropping a request cut short");
        state = 0;
    }
    while (ring_buf_get(&rx_ring, &c, 1) == 1) {
        switch (state) {
        case 0:
            if (c == KC_SYNC) {
                state = 1;
            }
            break;
        case 1:
            req_len = c;
            state = 2;
            break;
        case 2:
            req_len |= (uint16_t)c << 8;
            req_got = 0;
            state = (req_len >= 1 && req_len <= KC_REQ_MAX) ? 3 : 0;
            break;
        case 3:
            req[req_got++] = c;
            if (req_got == req_len) {
                state = 0;
                answer();
            }
            break;
        }
    }
}
static K_WORK_DEFINE(rx_work, rx_work_fn);

/* ---------- the port (interrupt) ---------- */

static void serial_cb(const struct device *dev, void *user_data) {
    if (!uart_irq_update(dev)) {
        return;
    }

    if (uart_irq_rx_ready(dev)) {
        uint8_t buf[64];
        int n;
        const uint32_t now = k_uptime_get_32();
        if (now - last_rx_ms > KC_GAP_MS) {
            atomic_set(&rx_gap, 1);
        }
        last_rx_ms = now;
        while ((n = uart_fifo_read(dev, buf, sizeof(buf))) > 0) {
            if (ring_buf_put(&rx_ring, buf, n) < n) {
                LOG_WRN("rx dropped");
            }
        }
        k_work_submit(&rx_work);
    }

    if (uart_irq_tx_ready(dev)) {
        uint8_t *buf;
        uint32_t len = ring_buf_get_claim(&tx_ring, &buf, KC_ANS_MAX);
        if (len == 0) {
            uart_irq_tx_disable(dev);
            return;
        }
        int sent = uart_fifo_fill(dev, buf, len);
        ring_buf_get_finish(&tx_ring, MAX(sent, 0));
    }
}

static int kc_usb_init(void) {
    if (!device_is_ready(uart_dev)) {
        LOG_ERR("USB serial port not ready");
        return -ENODEV;
    }
    int ret = uart_irq_callback_user_data_set(uart_dev, serial_cb, NULL);
    if (ret < 0) {
        LOG_ERR("could not set the serial callback (%d)", ret);
        return ret;
    }
    uart_irq_rx_enable(uart_dev);
    return 0;
}

SYS_INIT(kc_usb_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
