// SPDX-License-Identifier: GPL-2.0
// Samsung S6SY761 Touchscreen device driver
//
// Copyright (c) 2017 Samsung Electronics Co., Ltd.
// Copyright (c) 2017 Andi Shyti <andi@etezian.org>
//
// SPI transport: the framing of Samsung's sec_ts driver in Google's redbull
// kernel (drivers/input/touchscreen/sec_touch, GPL-2.0), used by the S6SY79x
// of the Pixel 5.

#include <linux/unaligned.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>

/* commands */
#define S6SY761_SENSE_ON		0x10
#define S6SY761_SENSE_OFF		0x11
#define S6SY761_TOUCH_FUNCTION		0x30 /* R/W for get/set */
#define S6SY761_FIRMWARE_INTEGRITY	0x21
#define S6SY761_PANEL_INFO		0x23
#define S6SY761_DEVICE_ID		0x52
#define S6SY761_BOOT_STATUS		0x55
#define S6SY761_READ_ONE_EVENT		0x60
#define S6SY761_READ_ALL_EVENT		0x61
#define S6SY761_CLEAR_EVENT_STACK	0x62
#define S6SY761_APPLICATION_MODE	0xe4

/* events */
#define S6SY761_EVENT_INFO		0x02
#define S6SY761_EVENT_VENDOR_INFO	0x07

/* info */
#define S6SY761_INFO_BOOT_COMPLETE	0x00

/* firmware status */
#define S6SY761_FW_OK			0x80

/*
 * the functionalities are put as a reference
 * as in the device I am using none of them
 * works therefore not used in this driver yet.
 */
/* touchscreen functionalities */
#define S6SY761_MASK_TOUCH		BIT(0)
#define S6SY761_MASK_HOVER		BIT(1)
#define S6SY761_MASK_COVER		BIT(2)
#define S6SY761_MASK_GLOVE		BIT(3)
#define S6SY761_MASK_STYLUS		BIT(4)
#define S6SY761_MASK_PALM		BIT(5)
#define S6SY761_MASK_WET		BIT(6)
#define S6SY761_MASK_PROXIMITY		BIT(7)

/* boot status (BS) */
#define S6SY761_BS_BOOT_LOADER		0x10
#define S6SY761_BS_APPLICATION		0x20

/* event id */
#define S6SY761_EVENT_ID_COORDINATE	0x00
#define S6SY761_EVENT_ID_STATUS		0x01

/* event register masks */
#define S6SY761_MASK_TOUCH_STATE	0xc0 /* byte 0 */
#define S6SY761_MASK_TID		0x3c
#define S6SY761_MASK_EID		0x03
#define S6SY761_MASK_X			0xf0 /* byte 3 */
#define S6SY761_MASK_Y			0x0f
#define S6SY761_MASK_Z			0x3f /* byte 6 */
#define S6SY761_MASK_LEFT_EVENTS	0x3f /* byte 7 */
#define S6SY761_MASK_TOUCH_TYPE		0xc0 /* MSB in byte 6, LSB in byte 7 */

/* event touch state values */
#define S6SY761_TS_NONE			0x00
#define S6SY761_TS_PRESS		0x01
#define S6SY761_TS_MOVE			0x02
#define S6SY761_TS_RELEASE		0x03

/* application modes */
#define S6SY761_APP_NORMAL		0x0
#define S6SY761_APP_LOW_POWER		0x1
#define S6SY761_APP_TEST		0x2
#define S6SY761_APP_FLASH		0x3
#define S6SY761_APP_SLEEP		0x4

#define S6SY761_EVENT_SIZE		8
#define S6SY761_EVENT_COUNT		32
#define S6SY761_DEVID_SIZE		3
#define S6SY761_PANEL_ID_SIZE		11
#define S6SY761_TS_STATUS_SIZE		5
#define S6SY761_MAX_FINGERS		10

#define S6SY761_DEV_NAME	"s6sy761"

/* after power-on/reset: poll for the boot-complete event */
#define S6SY761_BOOT_DELAY_MS		70
#define S6SY761_BOOT_POLL_MS		20
#define S6SY761_BOOT_POLL_COUNT		50

/*
 * SPI framing. Write: sync, 16-bit length of reg + data, 16-bit 0, reg,
 * data, checksum (byte sum). Read request: sync, 16-bit 1, 16-bit length,
 * reg, checksum; then, after a short delay, a separate read of sync,
 * lengths, reg, status, data, checksum (over all bytes before it).
 * Every transfer is zero-padded to a multiple of 4 bytes.
 */
#define S6SY761_SPI_SYNC		0xaa
#define S6SY761_SPI_HDR			5
#define S6SY761_SPI_RD_HDR		7
#define S6SY761_SPI_BUF_SIZE		ALIGN(S6SY761_SPI_RD_HDR + \
					      S6SY761_EVENT_SIZE * \
					      S6SY761_EVENT_COUNT + 1, 4)
#define S6SY761_SPI_RETRIES		3

enum s6sy761_regulators {
	S6SY761_REGULATOR_VDD,
	S6SY761_REGULATOR_AVDD,
};

struct s6sy761_data;

struct s6sy761_bus_ops {
	int (*read)(struct s6sy761_data *sdata, u8 reg, u8 *buf, u16 len);
	int (*write)(struct s6sy761_data *sdata, u8 reg, const u8 *buf,
		     u16 len);
};

struct s6sy761_data {
	struct device *dev;
	int irq;
	const struct s6sy761_bus_ops *ops;
	struct i2c_client *client;
	struct spi_device *spi;
	struct mutex io_lock;	/* SPI tx/rx buffers */
	u8 *tx;
	u8 *rx;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data regulators[2];
	struct input_dev *input;
	struct touchscreen_properties prop;

	u8 data[S6SY761_EVENT_SIZE * S6SY761_EVENT_COUNT];

	u16 devid;
	u8 tx_channel;
};

static int s6sy761_i2c_read(struct s6sy761_data *sdata, u8 reg,
			    u8 *buf, u16 len)
{
	struct i2c_client *client = sdata->client;
	struct i2c_msg msgs[2] = {
		{
			.addr	= client->addr,
			.len	= 1,
			.buf	= &reg,
		},
		{
			.addr	= client->addr,
			.flags	= I2C_M_RD,
			.len	= len,
			.buf	= buf,
		},
	};
	int ret;

	ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));
	if (ret < 0)
		return ret;

	return ret == ARRAY_SIZE(msgs) ? 0 : -EIO;
}

static int s6sy761_i2c_write(struct s6sy761_data *sdata, u8 reg,
			     const u8 *buf, u16 len)
{
	u8 msg[3];
	int ret;

	if (len > sizeof(msg) - 1)
		return -EINVAL;

	msg[0] = reg;
	if (len)
		memcpy(msg + 1, buf, len);

	ret = i2c_master_send(sdata->client, msg, len + 1);
	if (ret < 0)
		return ret;

	return ret == len + 1 ? 0 : -EIO;
}

static const struct s6sy761_bus_ops s6sy761_i2c_ops = {
	.read	= s6sy761_i2c_read,
	.write	= s6sy761_i2c_write,
};

static int s6sy761_spi_write(struct s6sy761_data *sdata, u8 reg,
			     const u8 *buf, u16 len)
{
	u8 *tx = sdata->tx;
	unsigned int n, i;
	int ret = -EIO, retry;
	u8 csum = 0;

	if (ALIGN(S6SY761_SPI_HDR + 1 + len + 1, 4) > S6SY761_SPI_BUF_SIZE)
		return -EINVAL;

	guard(mutex)(&sdata->io_lock);

	tx[0] = S6SY761_SPI_SYNC;
	tx[1] = (len + 1) >> 8;
	tx[2] = (len + 1) & 0xff;
	tx[3] = 0;
	tx[4] = 0;
	tx[5] = reg;
	if (len)
		memcpy(tx + S6SY761_SPI_HDR + 1, buf, len);

	n = S6SY761_SPI_HDR + 1 + len;
	for (i = 0; i < n; i++)
		csum += tx[i];
	tx[n++] = csum;
	memset(tx + n, 0, 3);
	n = ALIGN(n, 4);

	for (retry = 0; retry < S6SY761_SPI_RETRIES; retry++) {
		ret = spi_write(sdata->spi, tx, n);
		if (!ret)
			return 0;
		usleep_range(1000, 1100);
	}

	dev_err_ratelimited(sdata->dev, "write %#x failed: %d\n", reg, ret);
	return ret;
}

/* time the controller needs to prepare a reply (downstream sec_ts) */
static unsigned int s6sy761_spi_delay_us(u8 reg)
{
	switch (reg) {
	case S6SY761_READ_ALL_EVENT:
		return 500;
	case S6SY761_FIRMWARE_INTEGRITY:
		return 20000;
	default:
		return 100;
	}
}

static int s6sy761_spi_read(struct s6sy761_data *sdata, u8 reg,
			    u8 *buf, u16 len)
{
	unsigned int delay_us = s6sy761_spi_delay_us(reg);
	unsigned int rlen = ALIGN(S6SY761_SPI_RD_HDR + len + 1, 4);
	u8 *tx = sdata->tx, *rx = sdata->rx;
	int ret = -EIO, retry;
	unsigned int i;
	u8 csum;

	if (rlen > S6SY761_SPI_BUF_SIZE)
		return -EINVAL;

	guard(mutex)(&sdata->io_lock);

	tx[0] = S6SY761_SPI_SYNC;
	tx[1] = 0x00;
	tx[2] = 0x01;
	tx[3] = len >> 8;
	tx[4] = len & 0xff;
	tx[5] = reg;
	for (i = 0, csum = 0; i < S6SY761_SPI_HDR + 1; i++)
		csum += tx[i];
	tx[6] = csum;
	tx[7] = 0;

	for (retry = 0; retry < S6SY761_SPI_RETRIES; retry++) {
		if (retry)
			usleep_range(1000, 1100);

		ret = spi_write(sdata->spi, tx, 8);
		if (ret)
			continue;

		fsleep(delay_us);

		ret = spi_read(sdata->spi, rx, rlen);
		if (ret)
			continue;

		for (i = 0, csum = 0; i < S6SY761_SPI_RD_HDR + len; i++)
			csum += rx[i];

		if (rx[0] != S6SY761_SPI_SYNC || rx[5] != reg ||
		    rx[S6SY761_SPI_RD_HDR + len] != csum) {
			dev_dbg(sdata->dev, "read %#x: bad reply %*ph\n",
				reg, 8, rx);
			ret = -EIO;
			continue;
		}

		memcpy(buf, rx + S6SY761_SPI_RD_HDR, len);
		return 0;
	}

	dev_err_ratelimited(sdata->dev, "read %#x failed: %d (%*ph)\n",
			    reg, ret, 8, rx);
	return ret;
}

static const struct s6sy761_bus_ops s6sy761_spi_ops = {
	.read	= s6sy761_spi_read,
	.write	= s6sy761_spi_write,
};

static int s6sy761_read(struct s6sy761_data *sdata, u8 reg, u8 *buf, u16 len)
{
	return sdata->ops->read(sdata, reg, buf, len);
}

static int s6sy761_read_byte(struct s6sy761_data *sdata, u8 reg)
{
	u8 val;
	int ret;

	ret = s6sy761_read(sdata, reg, &val, 1);

	return ret ? ret : val;
}

static int s6sy761_write(struct s6sy761_data *sdata, u8 reg,
			 const u8 *buf, u16 len)
{
	return sdata->ops->write(sdata, reg, buf, len);
}

static int s6sy761_command(struct s6sy761_data *sdata, u8 cmd)
{
	return s6sy761_write(sdata, cmd, NULL, 0);
}

static int s6sy761_write_byte(struct s6sy761_data *sdata, u8 reg, u8 val)
{
	return s6sy761_write(sdata, reg, &val, 1);
}

static int s6sy761_read_events(struct s6sy761_data *sdata, u16 n_events)
{
	return s6sy761_read(sdata, S6SY761_READ_ALL_EVENT,
			    sdata->data + S6SY761_EVENT_SIZE,
			    n_events * S6SY761_EVENT_SIZE);
}

static void s6sy761_report_coordinates(struct s6sy761_data *sdata,
				       u8 *event, u8 tid)
{
	u8 major = event[4];
	u8 minor = event[5];
	u8 z = event[6] & S6SY761_MASK_Z;
	u16 x = (event[1] << 4) | ((event[3] & S6SY761_MASK_X) >> 4);
	u16 y = (event[2] << 4) | (event[3] & S6SY761_MASK_Y);

	input_mt_slot(sdata->input, tid);

	input_mt_report_slot_state(sdata->input, MT_TOOL_FINGER, true);
	input_report_abs(sdata->input, ABS_MT_POSITION_X, x);
	input_report_abs(sdata->input, ABS_MT_POSITION_Y, y);
	input_report_abs(sdata->input, ABS_MT_TOUCH_MAJOR, major);
	input_report_abs(sdata->input, ABS_MT_TOUCH_MINOR, minor);
	input_report_abs(sdata->input, ABS_MT_PRESSURE, z);

	input_sync(sdata->input);
}

static void s6sy761_report_release(struct s6sy761_data *sdata,
				   u8 *event, u8 tid)
{
	input_mt_slot(sdata->input, tid);
	input_mt_report_slot_state(sdata->input, MT_TOOL_FINGER, false);

	input_sync(sdata->input);
}

static void s6sy761_handle_coordinates(struct s6sy761_data *sdata, u8 *event)
{
	u8 tid;
	u8 touch_state;

	if (unlikely(!(event[0] & S6SY761_MASK_TID)))
		return;

	tid = ((event[0] & S6SY761_MASK_TID) >> 2) - 1;
	touch_state = (event[0] & S6SY761_MASK_TOUCH_STATE) >> 6;

	switch (touch_state) {

	case S6SY761_TS_NONE:
		break;
	case S6SY761_TS_RELEASE:
		s6sy761_report_release(sdata, event, tid);
		break;
	case S6SY761_TS_PRESS:
	case S6SY761_TS_MOVE:
		s6sy761_report_coordinates(sdata, event, tid);
		break;
	}
}

static void s6sy761_handle_events(struct s6sy761_data *sdata, u8 n_events)
{
	int i;

	for (i = 0; i < n_events; i++) {
		u8 *event = &sdata->data[i * S6SY761_EVENT_SIZE];
		u8 event_id = event[0] & S6SY761_MASK_EID;

		if (!event[0])
			return;

		switch (event_id) {

		case S6SY761_EVENT_ID_COORDINATE:
			s6sy761_handle_coordinates(sdata, event);
			break;

		case S6SY761_EVENT_ID_STATUS:
			break;

		default:
			break;
		}
	}
}

static irqreturn_t s6sy761_irq_handler(int irq, void *dev)
{
	struct s6sy761_data *sdata = dev;
	int ret;
	u8 n_events;

	ret = s6sy761_read(sdata, S6SY761_READ_ONE_EVENT, sdata->data,
			   S6SY761_EVENT_SIZE);
	if (ret < 0) {
		dev_err(sdata->dev, "failed to read events\n");
		return IRQ_HANDLED;
	}

	if (!sdata->data[0])
		return IRQ_HANDLED;

	n_events = sdata->data[7] & S6SY761_MASK_LEFT_EVENTS;
	if (unlikely(n_events > S6SY761_EVENT_COUNT - 1))
		return IRQ_HANDLED;

	if (n_events) {
		ret = s6sy761_read_events(sdata, n_events);
		if (ret < 0) {
			dev_err(sdata->dev, "failed to read events\n");
			return IRQ_HANDLED;
		}
	}

	s6sy761_handle_events(sdata, n_events +  1);

	return IRQ_HANDLED;
}

static int s6sy761_input_open(struct input_dev *dev)
{
	struct s6sy761_data *sdata = input_get_drvdata(dev);

	return s6sy761_command(sdata, S6SY761_SENSE_ON);
}

static void s6sy761_input_close(struct input_dev *dev)
{
	struct s6sy761_data *sdata = input_get_drvdata(dev);
	int ret;

	ret = s6sy761_command(sdata, S6SY761_SENSE_OFF);
	if (ret)
		dev_err(sdata->dev, "failed to turn off sensing\n");
}

static ssize_t s6sy761_sysfs_devid(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);

	return sprintf(buf, "%#x\n", sdata->devid);
}

static DEVICE_ATTR(devid, 0444, s6sy761_sysfs_devid, NULL);

static struct attribute *s6sy761_sysfs_attrs[] = {
	&dev_attr_devid.attr,
	NULL
};
ATTRIBUTE_GROUPS(s6sy761_sysfs);

static int s6sy761_wait_boot(struct s6sy761_data *sdata)
{
	u8 buffer[S6SY761_EVENT_SIZE] = { };
	int i, ret = -ENODEV;
	u8 event;

	for (i = 0; i < S6SY761_BOOT_POLL_COUNT; i++) {
		ret = s6sy761_read(sdata, S6SY761_READ_ONE_EVENT, buffer,
				   S6SY761_EVENT_SIZE);
		if (!ret) {
			event = (buffer[0] >> 2) & 0xf;
			if ((event == S6SY761_EVENT_INFO ||
			     event == S6SY761_EVENT_VENDOR_INFO) &&
			    buffer[1] == S6SY761_INFO_BOOT_COMPLETE)
				return 0;
		}
		msleep(S6SY761_BOOT_POLL_MS);
	}

	dev_err(sdata->dev, "no boot-complete event (%d, last %*ph)\n",
		ret, S6SY761_EVENT_SIZE, buffer);
	return -ENODEV;
}

static int s6sy761_power_on(struct s6sy761_data *sdata)
{
	static const u8 touch_function[2] = { S6SY761_MASK_TOUCH, 0 };
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(sdata->regulators),
				    sdata->regulators);
	if (ret)
		return ret;

	if (sdata->reset_gpio) {
		gpiod_set_value_cansleep(sdata->reset_gpio, 1);
		msleep(10);
		gpiod_set_value_cansleep(sdata->reset_gpio, 0);
	}

	msleep(S6SY761_BOOT_DELAY_MS);

	/* double check whether the touch is functional */
	ret = s6sy761_wait_boot(sdata);
	if (ret)
		return ret;

	ret = s6sy761_read_byte(sdata, S6SY761_BOOT_STATUS);
	if (ret < 0)
		return ret;

	/* for some reasons the device might be stuck in the bootloader */
	if (ret != S6SY761_BS_APPLICATION) {
		dev_err(sdata->dev, "not in application mode (%#x)\n", ret);
		return -ENODEV;
	}

	/* enable touch functionality (16 bit, little endian) */
	return s6sy761_write(sdata, S6SY761_TOUCH_FUNCTION, touch_function,
			     sizeof(touch_function));
}

static int s6sy761_hw_init(struct s6sy761_data *sdata,
			   unsigned int *max_x, unsigned int *max_y)
{
	u8 buffer[S6SY761_PANEL_ID_SIZE]; /* larger read size */
	int ret;

	ret = s6sy761_power_on(sdata);
	if (ret)
		return ret;

	ret = s6sy761_read(sdata, S6SY761_DEVICE_ID, buffer,
			   S6SY761_DEVID_SIZE);
	if (ret < 0)
		return ret;

	sdata->devid = get_unaligned_be16(buffer + 1);

	ret = s6sy761_read(sdata, S6SY761_PANEL_INFO, buffer,
			   S6SY761_PANEL_ID_SIZE);
	if (ret < 0)
		return ret;

	*max_x = get_unaligned_be16(buffer);
	*max_y = get_unaligned_be16(buffer + 2);

	/* if no tx channels defined, at least keep one */
	sdata->tx_channel = max_t(u8, buffer[8], 1);

	ret = s6sy761_read_byte(sdata, S6SY761_FIRMWARE_INTEGRITY);
	if (ret < 0)
		return ret;
	else if (!(ret & S6SY761_FW_OK)) {
		dev_err(sdata->dev, "firmware integrity %#x\n", ret);
		return -ENODEV;
	}

	dev_info(sdata->dev, "device id %#x, %ux%u, %u tx channels\n",
		 sdata->devid, *max_x, *max_y, sdata->tx_channel);

	return 0;
}

static void s6sy761_power_off(void *data)
{
	struct s6sy761_data *sdata = data;

	disable_irq(sdata->irq);
	regulator_bulk_disable(ARRAY_SIZE(sdata->regulators),
						sdata->regulators);
}

static int s6sy761_probe_common(struct s6sy761_data *sdata, u16 bustype)
{
	struct device *dev = sdata->dev;
	unsigned int max_x, max_y;
	int err;

	sdata->regulators[S6SY761_REGULATOR_VDD].supply = "vdd";
	sdata->regulators[S6SY761_REGULATOR_AVDD].supply = "avdd";
	err = devm_regulator_bulk_get(dev, ARRAY_SIZE(sdata->regulators),
				      sdata->regulators);
	if (err)
		return err;

	/* asserted (in reset) until power-on */
	sdata->reset_gpio = devm_gpiod_get_optional(dev, "reset",
						    GPIOD_OUT_HIGH);
	if (IS_ERR(sdata->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(sdata->reset_gpio),
				     "failed to get reset gpio\n");

	err = devm_add_action_or_reset(dev, s6sy761_power_off, sdata);
	if (err)
		return err;

	err = s6sy761_hw_init(sdata, &max_x, &max_y);
	if (err)
		return err;

	sdata->input = devm_input_allocate_device(dev);
	if (!sdata->input)
		return -ENOMEM;

	sdata->input->name = S6SY761_DEV_NAME;
	sdata->input->id.bustype = bustype;
	sdata->input->open = s6sy761_input_open;
	sdata->input->close = s6sy761_input_close;

	input_set_abs_params(sdata->input, ABS_MT_POSITION_X, 0, max_x, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_POSITION_Y, 0, max_y, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	input_set_abs_params(sdata->input, ABS_MT_PRESSURE, 0, 255, 0, 0);

	touchscreen_parse_properties(sdata->input, true, &sdata->prop);

	if (!input_abs_get_max(sdata->input, ABS_X) ||
	    !input_abs_get_max(sdata->input, ABS_Y)) {
		dev_warn(dev, "the axis have not been set\n");
	}

	err = input_mt_init_slots(sdata->input, sdata->tx_channel,
				  INPUT_MT_DIRECT);
	if (err)
		return err;

	input_set_drvdata(sdata->input, sdata);

	err = input_register_device(sdata->input);
	if (err)
		return err;

	err = devm_request_threaded_irq(dev, sdata->irq, NULL,
					s6sy761_irq_handler,
					IRQF_TRIGGER_LOW | IRQF_ONESHOT,
					"s6sy761_irq", sdata);
	if (err)
		return err;

	return devm_pm_runtime_enable(dev);
}

static int s6sy761_i2c_probe(struct i2c_client *client)
{
	struct s6sy761_data *sdata;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;

	sdata = devm_kzalloc(&client->dev, sizeof(*sdata), GFP_KERNEL);
	if (!sdata)
		return -ENOMEM;

	i2c_set_clientdata(client, sdata);
	sdata->dev = &client->dev;
	sdata->irq = client->irq;
	sdata->client = client;
	sdata->ops = &s6sy761_i2c_ops;

	return s6sy761_probe_common(sdata, BUS_I2C);
}

static int s6sy761_spi_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct s6sy761_data *sdata;
	int err;

	sdata = devm_kzalloc(dev, sizeof(*sdata), GFP_KERNEL);
	if (!sdata)
		return -ENOMEM;

	sdata->tx = devm_kzalloc(dev, S6SY761_SPI_BUF_SIZE, GFP_KERNEL);
	sdata->rx = devm_kzalloc(dev, S6SY761_SPI_BUF_SIZE, GFP_KERNEL);
	if (!sdata->tx || !sdata->rx)
		return -ENOMEM;

	err = devm_mutex_init(dev, &sdata->io_lock);
	if (err)
		return err;

	spi->bits_per_word = 8;
	err = spi_setup(spi);
	if (err)
		return err;

	spi_set_drvdata(spi, sdata);
	sdata->dev = dev;
	sdata->irq = spi->irq;
	sdata->spi = spi;
	sdata->ops = &s6sy761_spi_ops;

	return s6sy761_probe_common(sdata, BUS_SPI);
}

static int s6sy761_runtime_suspend(struct device *dev)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);

	return s6sy761_write_byte(sdata, S6SY761_APPLICATION_MODE,
				  S6SY761_APP_SLEEP);
}

static int s6sy761_runtime_resume(struct device *dev)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);

	return s6sy761_write_byte(sdata, S6SY761_APPLICATION_MODE,
				  S6SY761_APP_NORMAL);
}

static int s6sy761_suspend(struct device *dev)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);

	s6sy761_power_off(sdata);

	return 0;
}

static int s6sy761_resume(struct device *dev)
{
	struct s6sy761_data *sdata = dev_get_drvdata(dev);
	int err;

	err = s6sy761_power_on(sdata);
	if (err)
		return err;

	enable_irq(sdata->irq);

	guard(mutex)(&sdata->input->mutex);

	if (!input_device_enabled(sdata->input))
		return 0;

	err = s6sy761_command(sdata, S6SY761_SENSE_ON);

	return err;
}

static const struct dev_pm_ops s6sy761_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(s6sy761_suspend, s6sy761_resume)
	RUNTIME_PM_OPS(s6sy761_runtime_suspend, s6sy761_runtime_resume, NULL)
};

#ifdef CONFIG_OF
static const struct of_device_id s6sy761_of_match[] = {
	{ .compatible = "samsung,s6sy761", },
	{ },
};
MODULE_DEVICE_TABLE(of, s6sy761_of_match);
#endif

static const struct i2c_device_id s6sy761_id[] = {
	{ .name = "s6sy761" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, s6sy761_id);

static struct i2c_driver s6sy761_driver = {
	.driver = {
		.name = S6SY761_DEV_NAME,
		.dev_groups = s6sy761_sysfs_groups,
		.of_match_table = of_match_ptr(s6sy761_of_match),
		.pm = pm_ptr(&s6sy761_pm_ops),
	},
	.probe = s6sy761_i2c_probe,
	.id_table = s6sy761_id,
};

static const struct spi_device_id s6sy761_spi_id[] = {
	{ .name = "s6sy761" },
	{ }
};
MODULE_DEVICE_TABLE(spi, s6sy761_spi_id);

static struct spi_driver s6sy761_spi_driver = {
	.driver = {
		.name = S6SY761_DEV_NAME,
		.dev_groups = s6sy761_sysfs_groups,
		.of_match_table = of_match_ptr(s6sy761_of_match),
		.pm = pm_ptr(&s6sy761_pm_ops),
	},
	.probe = s6sy761_spi_probe,
	.id_table = s6sy761_spi_id,
};

static int __init s6sy761_init(void)
{
	int ret;

	ret = i2c_add_driver(&s6sy761_driver);
	if (ret)
		return ret;

	ret = spi_register_driver(&s6sy761_spi_driver);
	if (ret)
		i2c_del_driver(&s6sy761_driver);

	return ret;
}
module_init(s6sy761_init);

static void __exit s6sy761_exit(void)
{
	spi_unregister_driver(&s6sy761_spi_driver);
	i2c_del_driver(&s6sy761_driver);
}
module_exit(s6sy761_exit);

MODULE_AUTHOR("Andi Shyti <andi.shyti@samsung.com>");
MODULE_DESCRIPTION("Samsung S6SY761 Touch Screen");
MODULE_LICENSE("GPL v2");
