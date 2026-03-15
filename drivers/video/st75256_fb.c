#include <linux/module.h>
#include <linux/spi/spi.h>
#include <linux/fb.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/vmalloc.h>
#include <linux/timer.h>
#include <linux/jiffies.h>

#define SCREEN_WIDTH 256
#define SCREEN_HEIGHT 128
#define SCREEN_BPP 1 // 1 bit per pixel (monochrome)

struct st75256_data {
	struct spi_device *spi;
	struct fb_info *fb_info;
	u8 *buffer; // Framebuffer buffer
	struct gpio_desc *reset_gpio; // RESET pin
	struct gpio_desc *dc_gpio; // DC pin
	struct hrtimer refresh_timer;
	struct work_struct refresh_work;
	ktime_t refresh_period;
};

static enum hrtimer_restart
st75256_refresh_timer_callback(struct hrtimer *timer)
{
	struct st75256_data *data =
		container_of(timer, struct st75256_data, refresh_timer);

	schedule_work(&data->refresh_work); // 触发刷新工作
	hrtimer_forward_now(timer, data->refresh_period); // 下次触发
	return HRTIMER_RESTART;
}

// SPI communication function
static int st75256_spi_write(struct st75256_data *data, const u8 *buf, int len,
			     bool is_data)
{
	gpiod_set_value(data->dc_gpio,
			is_data ? 1 : 0); // DC pin: command=0, data=1
	struct spi_transfer t = { .tx_buf = buf, .len = len };
	struct spi_message m;
	spi_message_init(&m);
	spi_message_add_tail(&t, &m);
	return spi_sync(data->spi, &m);
}

// Send command
static void st75256_write_cmd(struct st75256_data *data, u8 cmd)
{
	st75256_spi_write(data, &cmd, 1, false);
}

// Send data
static void st75256_write_data(struct st75256_data *data, const u8 *buf,
			       int len)
{
	st75256_spi_write(data, buf, len, true);
}

// Screen initialization
static void st75256_init(struct st75256_data *data)
{
	// Reset the LCD
	gpiod_set_value(data->reset_gpio, 0); // Pull RESET low
	msleep(100);
	gpiod_set_value(data->reset_gpio, 1); // Pull RESET high
	msleep(100);

	// Initialization commands (based on ST75256 datasheet)
	st75256_write_cmd(data, 0x30); // EXT=0
	st75256_write_cmd(data, 0x94); // Sleep out
	st75256_write_cmd(data, 0x31); // EXT=1
	st75256_write_cmd(data, 0xD7); // Autoread disable
	st75256_write_data(data, (u8[]){ 0x9F }, 1);

	st75256_write_cmd(data, 0x32); // Analog SET
	st75256_write_data(data, (u8[]){ 0x00, 0x01, 0x03 },
			   3); // OSC, Booster, Bias

	st75256_write_cmd(data, 0x20); // Gray Level (simplified for monochrome)
	st75256_write_data(data,
			   (u8[]){ 0x01, 0x03, 0x05, 0x07, 0x09, 0x0B, 0x0D,
				   0x10, 0x11, 0x13, 0x15, 0x17, 0x19, 0x1B,
				   0x1D, 0x1F },
			   16);

	st75256_write_cmd(data, 0x30); // EXT=0
	st75256_write_cmd(data, 0x75); // Page Address
	st75256_write_data(data, (u8[]){ 0x00, 0x13 }, 2); // 0-20
	st75256_write_cmd(data, 0x15); // Column Address
	st75256_write_data(data, (u8[]){ 0x00, 0xFF }, 2); // 0-255

	st75256_write_cmd(data, 0xBC); // Data scan direction
	st75256_write_data(data, (u8[]){ 0x00 }, 1);

	st75256_write_cmd(data, 0xA7);

	st75256_write_cmd(data, 0x0C);

	st75256_write_cmd(data, 0xCA); // Display Control
	st75256_write_data(data, (u8[]){ 0x00, 0x9F, 0x20 }, 3);

	st75256_write_cmd(data, 0xF0); // Display Mode
	st75256_write_data(data, (u8[]){ 0x10 }, 1); // Monochrome Mode

	st75256_write_cmd(data, 0x81); // EV control
	st75256_write_data(data, (u8[]){ 0x36, 0x04 }, 2);

	st75256_write_cmd(data, 0x20); // Power control
	st75256_write_data(data, (u8[]){ 0x0B }, 1);
	udelay(100);

	st75256_write_cmd(data, 0xAF); // Display on
}

// Update the display
static void st75256_update_display(struct st75256_data *data)
{
	struct fb_info *info = data->fb_info;
	int line_length = info->fix.line_length;
	u8 *dst = info->screen_base;

	st75256_write_cmd(data, 0x15); // Column Address
	st75256_write_data(data, (u8[]){ 0x00, 0xFF }, 2);
	st75256_write_cmd(data, 0x75); // Page Address
	st75256_write_data(data, (u8[]){ 0x04, 0x13 }, 2);
	st75256_write_cmd(data, 0x30);
	st75256_write_cmd(data, 0x5C); // Write data

	for (int page = 0; page < 16; page++) {
		for (int x = 0; x < 256; x++) {
			u8 ch = 0;
			for (int bit = 0; bit < 8; bit++) {
				int y = page * 8 + bit;
				int byte_index = y * line_length + (x >> 3);
				int bit_index = x & 7;
				u8 src = dst[byte_index];
				int pixel = (src >> bit_index) & 1;
				ch |= pixel
				      << bit; // 或 <<(7-bit)，取决于 COM 扫描方向
			}
			st75256_write_data(data, &ch, 1);
		}
	}
}

static void st75256_refresh_work_func(struct work_struct *work)
{
	struct st75256_data *data =
		container_of(work, struct st75256_data, refresh_work);
	st75256_update_display(data);
}

// static void st75256_deferred_io(struct fb_info *info,
// 				struct list_head *pagelist)
// {
// 	struct st75256_data *data = info->par;

// 	printk(KERN_INFO "ST75256: Freshing\n");
// 	st75256_update_display(data); // 更新整个屏幕，也可以优化成只刷新脏区域
// }

// static struct fb_deferred_io d_io = {
//         .delay          = HZ/10, // 每秒更新 10 次
//         .deferred_io    = st75256_deferred_io,
// };

// Set color registers (for monochrome screen)
static int st75256_fb_setcolreg(unsigned int regno, unsigned int red,
				unsigned int green, unsigned int blue,
				unsigned int transp, struct fb_info *info)
{
	if (regno >= 2) // Monochrome: only 0 (black) and 1 (white)
		return -EINVAL;
	return 0; // No color mapping needed for 1-bit display
}

// Draw images (e.g., cursor) on the monochrome screen
static void st75256_fb_imageblit(struct fb_info *info,
				 const struct fb_image *image)
{
	// struct st75256_data *data = info->par;

	cfb_imageblit(info, image);

	// st75256_update_display(data);
}

static void st75256_fb_fillrect(struct fb_info *info,
				const struct fb_fillrect *rect)
{
	// struct st75256_data *data = info->par;

	cfb_fillrect(info, rect);

	// st75256_update_display(data);
}

static void st75256_fb_copyarea(struct fb_info *info,
				const struct fb_copyarea *region)
{
	// struct st75256_data *data = info->par;

	cfb_copyarea(info, region);

	// st75256_update_display(data);
}

static int st75256_fb_mmap(struct fb_info *info, struct vm_area_struct *vma)
{
	unsigned long pfn = virt_to_phys(info->screen_base) >> PAGE_SHIFT;
	unsigned long size = vma->vm_end - vma->vm_start;

	if (size > info->fix.smem_len)
		return -EINVAL;

	if (remap_pfn_range(vma, vma->vm_start, pfn, size, vma->vm_page_prot))
		return -EAGAIN;

	return 0;
}

/*————————————————

                            版权声明：本文为博主原创文章，遵循 CC 4.0 BY-SA 版权协议，转载请附上原文出处链接和本声明。
                        
原文链接：https://blog.csdn.net/qq_16054639/article/details/107620360*/

// Define framebuffer operations
static struct fb_ops st75256_fb_ops = {
	.fb_read = fb_sys_read,
	.fb_write = fb_sys_write,
	.fb_mmap = st75256_fb_mmap,
	.fb_setcolreg = st75256_fb_setcolreg,
	.fb_imageblit = st75256_fb_imageblit,
	.fb_fillrect = st75256_fb_fillrect,
	.fb_copyarea = st75256_fb_copyarea,
	// Add more operations if needed
};

// SPI probe function
static int st75256_probe(struct spi_device *spi)
{
	struct st75256_data *data;
	struct fb_info *fb_info;
	int ret;

	// Allocate private data
	data = devm_kzalloc(&spi->dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->spi = spi;
	spi_set_drvdata(spi, data);

	// Get RESET and DC GPIOs
	data->reset_gpio = devm_gpiod_get(&spi->dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(data->reset_gpio)) {
		dev_err(&spi->dev, "Failed to get reset GPIO: %ld\n",
			PTR_ERR(data->reset_gpio));
		return PTR_ERR(data->reset_gpio);
	}

	data->dc_gpio = devm_gpiod_get(&spi->dev, "dc", GPIOD_OUT_LOW);
	if (IS_ERR(data->dc_gpio)) {
		dev_err(&spi->dev, "Failed to get dc GPIO: %ld\n",
			PTR_ERR(data->dc_gpio));
		return PTR_ERR(data->dc_gpio);
	}

	// Allocate framebuffer device
	fb_info = framebuffer_alloc(0, &spi->dev);
	if (!fb_info)
		return -ENOMEM;

	data->fb_info = fb_info;
	fb_info->par = data;

	// Configure framebuffer parameters
	fb_info->fbops = &st75256_fb_ops;
	fb_info->var.xres = SCREEN_WIDTH;
	fb_info->var.yres = SCREEN_HEIGHT;
	fb_info->var.bits_per_pixel = SCREEN_BPP;
	fb_info->var.grayscale = 1; // Monochrome
	fb_info->fix.smem_len = SCREEN_WIDTH * SCREEN_HEIGHT / 8;
	fb_info->fix.line_length = SCREEN_WIDTH / 8;
	fb_info->var.red.offset = 0;
	fb_info->var.red.length = 1;
	fb_info->var.green.offset = 0;
	fb_info->var.green.length = 1;
	fb_info->var.blue.offset = 0;
	fb_info->var.blue.length = 1;
	fb_info->var.transp.offset = 0;
	fb_info->var.transp.length = 0;

	// Allocate buffer
	data->buffer = kmalloc(fb_info->fix.smem_len, GFP_KERNEL | __GFP_ZERO);
	if (!data->buffer) {
		ret = -ENOMEM;
		goto err_fb_release;
	}
	fb_info->screen_base = data->buffer;

	// Initialize the screen
	st75256_init(data);
	printk(KERN_INFO "ST75256: Framebuffer initialized, Testing\n");
	memset(data->buffer, 0x00, fb_info->fix.smem_len); // 全黑
	st75256_update_display(data);
	msleep(1000);
	printk(KERN_INFO "ST75256: Clearing\n");
	memset(data->buffer, 0xFF, fb_info->fix.smem_len); // 全白
	st75256_update_display(data);
	msleep(1000);

	// fb_info->fbdefio = &d_io;
	// fb_deferred_io_init(fb_info);

	data->refresh_period =
		ktime_set(0, 1000 * 1000 * 1000 / 25); // 100ms 刷新一次
	INIT_WORK(&data->refresh_work, st75256_refresh_work_func);

	hrtimer_init(&data->refresh_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	data->refresh_timer.function = st75256_refresh_timer_callback;
	hrtimer_start(&data->refresh_timer, data->refresh_period,
		      HRTIMER_MODE_REL);

	// Register framebuffer device
	ret = register_framebuffer(fb_info);
	if (ret < 0) {
		dev_err(&spi->dev, "Failed to register framebuffer: %d\n", ret);
		goto err_fb_release;
	}

	dev_info(&spi->dev, "ST75256 framebuffer driver loaded\n");
	return 0;

err_fb_release:
	framebuffer_release(fb_info);
	return ret;
}

// SPI remove function
static void st75256_remove(struct spi_device *spi)
{
	struct st75256_data *data = spi_get_drvdata(spi);
	printk(KERN_INFO "ST75256: Closing\n");
	hrtimer_cancel(&data->refresh_timer);
	cancel_work_sync(&data->refresh_work);
	memset(data->buffer, 0xFF, 256 * 128 / 8); // 全白
	st75256_update_display(data);
	st75256_write_cmd(data, 0x30); // EXT=0
	st75256_write_cmd(data, 0xAE); // Display off
	// fb_deferred_io_cleanup(data->fb_info);
	unregister_framebuffer(data->fb_info);
	framebuffer_release(data->fb_info);
}

// SPI shutdown function
static void st75256_shutdown(struct spi_device *spi)
{
	struct st75256_data *data = spi_get_drvdata(spi);
	printk(KERN_INFO "ST75256: Closing\n");
	hrtimer_cancel(&data->refresh_timer);
	cancel_work_sync(&data->refresh_work);
	memset(data->buffer, 0xFF, 256 * 128 / 8); // 全白
	st75256_update_display(data);
	st75256_write_cmd(data, 0x30); // EXT=0
	st75256_write_cmd(data, 0xAE); // Display off
	// fb_deferred_io_cleanup(data->fb_info);
	unregister_framebuffer(data->fb_info);
	framebuffer_release(data->fb_info);
}

static const struct spi_device_id st75256_id[] = { { "st75256", 0 }, {} };
MODULE_DEVICE_TABLE(spi, st75256_id);

static struct spi_driver st75256_driver = {
    .driver = {
        .name = "st75256",
        .owner = THIS_MODULE,
    },
    .probe = st75256_probe,
    .remove = st75256_remove,
	.shutdown = st75256_shutdown,   // ← 这里
    .id_table = st75256_id,
};

module_spi_driver(st75256_driver);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Your Name");
MODULE_DESCRIPTION("ST75256 SPI LCD Framebuffer Driver");
