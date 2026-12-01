/*
 * Copyright © 2026 Owen Kent
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the "Software"),
 * to deal in the Software without restriction, including without limitation
 * the rights to use, copy, modify, merge, publish, distribute, sublicense,
 * and/or sell copies of the Software, and to permit persons to whom the
 * Software is furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice (including the next
 * paragraph) shall be included in all copies or substantial portions of the
 * Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.  IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
 * DEALINGS IN THE SOFTWARE.
 */

#include "config.h"

#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "evdev.h"

#define DEFAULT_CLICK_LOCK_TIMEOUT usec_from_millis(1200)
#define MAX_CLICK_LOCK_TIMEOUT usec_from_millis(10000)
#define DEFAULT_CLICK_LOCK_THRESHOLD 1.0 /* mm */
#define MAX_CLICK_LOCK_THRESHOLD 20.0    /* mm */

/*
 * The filter sits in evdev_pointer_notify_button(), after left-handed
 * mapping and middle button emulation and before the key down count, so
 * it sees the logical buttons and a discarded release leaves the button
 * down for the rest of libinput. A locked button is released through
 * evdev_pointer_post_button(), below the filter.
 */

enum click_lock_event {
	CLICK_LOCK_EVENT_BUTTON_PRESS = 50,
	CLICK_LOCK_EVENT_BUTTON_RELEASE,
	CLICK_LOCK_EVENT_OTHERBUTTON_PRESS,
	CLICK_LOCK_EVENT_OTHERBUTTON_RELEASE,
	CLICK_LOCK_EVENT_MOTION,
	CLICK_LOCK_EVENT_TIMEOUT,
	CLICK_LOCK_EVENT_CANCEL,
	CLICK_LOCK_EVENT_RESET,
};

static inline const char *
click_lock_state_to_str(enum evdev_click_lock_state state)
{
	switch (state) {
	CASE_RETURN_STRING(CLICK_LOCK_STATE_IDLE);
	CASE_RETURN_STRING(CLICK_LOCK_STATE_FIRST_IS_DOWN);
	CASE_RETURN_STRING(CLICK_LOCK_STATE_FIRST_IS_DOWN_LOCKABLE);
	CASE_RETURN_STRING(CLICK_LOCK_STATE_LOCKED);
	CASE_RETURN_STRING(CLICK_LOCK_STATE_IS_DOWN_WHILE_LOCKED);
	}

	return NULL;
}

static inline const char *
click_lock_event_to_str(enum click_lock_event event)
{
	switch (event) {
	CASE_RETURN_STRING(CLICK_LOCK_EVENT_BUTTON_PRESS);
	CASE_RETURN_STRING(CLICK_LOCK_EVENT_BUTTON_RELEASE);
	CASE_RETURN_STRING(CLICK_LOCK_EVENT_OTHERBUTTON_PRESS);
	CASE_RETURN_STRING(CLICK_LOCK_EVENT_OTHERBUTTON_RELEASE);
	CASE_RETURN_STRING(CLICK_LOCK_EVENT_MOTION);
	CASE_RETURN_STRING(CLICK_LOCK_EVENT_TIMEOUT);
	CASE_RETURN_STRING(CLICK_LOCK_EVENT_CANCEL);
	CASE_RETURN_STRING(CLICK_LOCK_EVENT_RESET);
	}

	return NULL;
}

static inline bool
click_lock_buttons_contain(const uint32_t *buttons, size_t nbuttons, uint32_t code)
{
	for (size_t i = 0; i < nbuttons; i++) {
		if (buttons[i] == code)
			return true;
	}

	return false;
}

static inline void
log_click_lock_bug(struct evdev_device *device, enum click_lock_event event)
{
	evdev_log_bug_libinput(device,
			       "click lock: invalid event %s in state %s (%s)\n",
			       click_lock_event_to_str(event),
			       click_lock_state_to_str(device->click_lock.state),
			       evdev_usage_code_name(device->click_lock.button));
}

static inline void
click_lock_set_state(struct evdev_device *device, enum evdev_click_lock_state state)
{
	device->click_lock.state = state;
}

/* Release the locked button and go to the given state */
static void
click_lock_unlock(struct evdev_device *device,
		  usec_t time,
		  enum evdev_click_lock_state state)
{
	/* Change the state first, posting the release runs the deferred
	 * left-handed and scroll method changes */
	click_lock_set_state(device, state);
	evdev_pointer_post_button(device,
				  time,
				  device->click_lock.button,
				  LIBINPUT_BUTTON_STATE_RELEASED);
}

/* The handlers return true if the button event should be discarded */

static bool
click_lock_idle_handle_event(struct evdev_device *device,
			     enum click_lock_event event,
			     usec_t time)
{
	switch (event) {
	case CLICK_LOCK_EVENT_BUTTON_PRESS:
		device->click_lock.deadline =
			usec_add(time, device->click_lock.timeout);
		device->click_lock.moved = (struct device_float_coords){ 0.0, 0.0 };
		click_lock_set_state(device, CLICK_LOCK_STATE_FIRST_IS_DOWN);
		break;
	case CLICK_LOCK_EVENT_BUTTON_RELEASE:
	case CLICK_LOCK_EVENT_TIMEOUT:
		log_click_lock_bug(device, event);
		break;
	case CLICK_LOCK_EVENT_OTHERBUTTON_PRESS:
	case CLICK_LOCK_EVENT_OTHERBUTTON_RELEASE:
	case CLICK_LOCK_EVENT_MOTION:
	case CLICK_LOCK_EVENT_CANCEL:
	case CLICK_LOCK_EVENT_RESET:
		break;
	}

	return false;
}

static bool
click_lock_first_is_down_handle_event(struct evdev_device *device,
				      enum click_lock_event event,
				      usec_t time)
{
	switch (event) {
	case CLICK_LOCK_EVENT_TIMEOUT:
		click_lock_set_state(device, CLICK_LOCK_STATE_FIRST_IS_DOWN_LOCKABLE);
		break;
	case CLICK_LOCK_EVENT_OTHERBUTTON_RELEASE:
		/* No other button was down at the press and any other
		 * press ends the hold */
		log_click_lock_bug(device, event);
		break;
	case CLICK_LOCK_EVENT_BUTTON_RELEASE: /* a normal click */
	case CLICK_LOCK_EVENT_BUTTON_PRESS:   /* overlapping presses */
	case CLICK_LOCK_EVENT_OTHERBUTTON_PRESS:
	case CLICK_LOCK_EVENT_MOTION:
	case CLICK_LOCK_EVENT_CANCEL:
	case CLICK_LOCK_EVENT_RESET:
		click_lock_set_state(device, CLICK_LOCK_STATE_IDLE);
		break;
	}

	return false;
}

static bool
click_lock_first_is_down_lockable_handle_event(struct evdev_device *device,
					       enum click_lock_event event,
					       usec_t time)
{
	switch (event) {
	case CLICK_LOCK_EVENT_BUTTON_RELEASE:
		click_lock_set_state(device, CLICK_LOCK_STATE_LOCKED);
		return true;
	case CLICK_LOCK_EVENT_TIMEOUT:
	case CLICK_LOCK_EVENT_OTHERBUTTON_RELEASE:
		log_click_lock_bug(device, event);
		break;
	case CLICK_LOCK_EVENT_BUTTON_PRESS:
	case CLICK_LOCK_EVENT_OTHERBUTTON_PRESS:
	case CLICK_LOCK_EVENT_MOTION:
	case CLICK_LOCK_EVENT_CANCEL:
	case CLICK_LOCK_EVENT_RESET:
		click_lock_set_state(device, CLICK_LOCK_STATE_IDLE);
		break;
	}

	return false;
}

static bool
click_lock_locked_handle_event(struct evdev_device *device,
			       enum click_lock_event event,
			       usec_t time)
{
	switch (event) {
	case CLICK_LOCK_EVENT_BUTTON_PRESS:
		click_lock_unlock(device, time, CLICK_LOCK_STATE_IS_DOWN_WHILE_LOCKED);
		return true;
	case CLICK_LOCK_EVENT_OTHERBUTTON_PRESS:
	case CLICK_LOCK_EVENT_CANCEL:
	case CLICK_LOCK_EVENT_RESET:
		click_lock_unlock(device, time, CLICK_LOCK_STATE_IDLE);
		break;
	case CLICK_LOCK_EVENT_BUTTON_RELEASE:
		/* The button is physically up: there is no press this
		 * release could belong to. Let it end the lock, the button
		 * is up for the rest of libinput after it. */
		log_click_lock_bug(device, event);
		click_lock_set_state(device, CLICK_LOCK_STATE_IDLE);
		break;
	case CLICK_LOCK_EVENT_OTHERBUTTON_RELEASE:
	case CLICK_LOCK_EVENT_TIMEOUT:
		log_click_lock_bug(device, event);
		break;
	case CLICK_LOCK_EVENT_MOTION:
		break;
	}

	return false;
}

static bool
click_lock_is_down_while_locked_handle_event(struct evdev_device *device,
					     enum click_lock_event event,
					     usec_t time)
{
	switch (event) {
	case CLICK_LOCK_EVENT_BUTTON_RELEASE:
		click_lock_set_state(device, CLICK_LOCK_STATE_IDLE);
		return true;
	case CLICK_LOCK_EVENT_RESET:
		click_lock_set_state(device, CLICK_LOCK_STATE_IDLE);
		break;
	case CLICK_LOCK_EVENT_TIMEOUT:
		log_click_lock_bug(device, event);
		break;
	case CLICK_LOCK_EVENT_BUTTON_PRESS: /* overlapping presses */
	case CLICK_LOCK_EVENT_OTHERBUTTON_PRESS:
	case CLICK_LOCK_EVENT_OTHERBUTTON_RELEASE:
	case CLICK_LOCK_EVENT_MOTION:
	case CLICK_LOCK_EVENT_CANCEL:
		break;
	}

	return false;
}

static bool
click_lock_handle_state(struct evdev_device *device,
			enum click_lock_event event,
			usec_t time)
{
	enum evdev_click_lock_state current = device->click_lock.state;
	bool discard = false;

	switch (current) {
	case CLICK_LOCK_STATE_IDLE:
		discard = click_lock_idle_handle_event(device, event, time);
		break;
	case CLICK_LOCK_STATE_FIRST_IS_DOWN:
		discard = click_lock_first_is_down_handle_event(device, event, time);
		break;
	case CLICK_LOCK_STATE_FIRST_IS_DOWN_LOCKABLE:
		discard = click_lock_first_is_down_lockable_handle_event(device,
									 event,
									 time);
		break;
	case CLICK_LOCK_STATE_LOCKED:
		discard = click_lock_locked_handle_event(device, event, time);
		break;
	case CLICK_LOCK_STATE_IS_DOWN_WHILE_LOCKED:
		discard = click_lock_is_down_while_locked_handle_event(device,
								       event,
								       time);
		break;
	}

	evdev_log_debug(device,
			"click lock: %s → %s → %s (%s)%s\n",
			click_lock_state_to_str(current),
			click_lock_event_to_str(event),
			click_lock_state_to_str(device->click_lock.state),
			evdev_usage_code_name(device->click_lock.button),
			discard ? ", discarded" : "");

	return discard;
}

static bool
click_lock_handle_event(struct evdev_device *device,
			enum click_lock_event event,
			usec_t time)
{
	/* There is no timer: the timeout comes before the first event at
	 * or after it, as it would for a timer that is flushed before each
	 * frame */
	if (device->click_lock.state == CLICK_LOCK_STATE_FIRST_IS_DOWN &&
	    usec_cmp(time, device->click_lock.deadline) >= 0)
		click_lock_handle_state(device, CLICK_LOCK_EVENT_TIMEOUT, time);

	return click_lock_handle_state(device, event, time);
}

/* Release a locked button, stop tracking a held one */
static void
click_lock_cancel(struct evdev_device *device)
{
	click_lock_handle_event(device,
				CLICK_LOCK_EVENT_CANCEL,
				libinput_now(evdev_libinput_context(device)));
}

/* The device's buttons were reset, e.g. on suspend: a locked button is
 * released, and the release of a discarded press that is still down is
 * not going to come. */
void
evdev_click_lock_reset(struct evdev_device *device, usec_t time)
{
	click_lock_handle_event(device, CLICK_LOCK_EVENT_RESET, time);
}

static bool
click_lock_any_button_down(const struct evdev_device *device)
{
	for (unsigned int code = BTN_MISC; code <= KEY_MAX; code++) {
		if (device->key_count[code] != 0 &&
		    evdev_usage_is_button(evdev_usage_from_code(EV_KEY, code)))
			return true;
	}

	/* The on-button scroll button is held. Its press is only posted
	 * together with its release, so it is not in the down counts. */
	if (device->scroll.method == LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN &&
	    device->scroll.button_scroll_state != BUTTONSCROLL_IDLE)
		return true;

	/* Middle button emulation turned left and right into a middle
	 * button and released it again for another button, but left or
	 * right is still physically down and not in the counts */
	switch (device->middlebutton.state) {
	case MIDDLEBUTTON_IGNORE_LR:
	case MIDDLEBUTTON_IGNORE_L:
	case MIDDLEBUTTON_IGNORE_R:
		return true;
	case MIDDLEBUTTON_IDLE:
	case MIDDLEBUTTON_LEFT_DOWN:
	case MIDDLEBUTTON_RIGHT_DOWN:
	case MIDDLEBUTTON_MIDDLE:
	case MIDDLEBUTTON_LEFT_UP_PENDING:
	case MIDDLEBUTTON_RIGHT_UP_PENDING:
	case MIDDLEBUTTON_PASSTHROUGH:
		break;
	}

	return false;
}

/* Whether a press in IDLE starts a hold */
static bool
click_lock_may_hold(struct evdev_device *device, evdev_usage_t button)
{
	if (device->click_lock.mode == LIBINPUT_CONFIG_CLICK_LOCK_DISABLED)
		return false;

	if (evdev_usage_type(button) != EV_KEY ||
	    !click_lock_buttons_contain(device->click_lock.buttons,
					device->click_lock.nbuttons,
					evdev_usage_code(button)))
		return false;

	/* The on-button scroll button never locks */
	if (device->scroll.method == LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN &&
	    evdev_usage_cmp(button, device->scroll.button) == 0)
		return false;

	/* Not a hold if any button is down already */
	return !click_lock_any_button_down(device);
}

static enum click_lock_event
click_lock_button_event(struct evdev_device *device,
			evdev_usage_t button,
			enum libinput_button_state state)
{
	bool is_press = state == LIBINPUT_BUTTON_STATE_PRESSED;
	bool is_tracked;

	if (device->click_lock.state == CLICK_LOCK_STATE_IDLE) {
		is_tracked = is_press && click_lock_may_hold(device, button);
		if (is_tracked)
			device->click_lock.button = button;
	} else {
		is_tracked = evdev_usage_cmp(button, device->click_lock.button) == 0;
	}

	if (is_tracked)
		return is_press ? CLICK_LOCK_EVENT_BUTTON_PRESS
				: CLICK_LOCK_EVENT_BUTTON_RELEASE;

	return is_press ? CLICK_LOCK_EVENT_OTHERBUTTON_PRESS
			: CLICK_LOCK_EVENT_OTHERBUTTON_RELEASE;
}

/*
 * Filter a button event through click lock
 *
 * Return true if the event should be discarded
 */
bool
evdev_click_lock_filter_button(struct evdev_device *device,
			       usec_t time,
			       evdev_usage_t button,
			       enum libinput_button_state state)
{
	enum click_lock_event event = click_lock_button_event(device, button, state);

	return click_lock_handle_event(device, event, time);
}

void
evdev_click_lock_handle_motion(struct evdev_device *device,
			       usec_t time,
			       const struct device_float_coords *delta)
{
	/* Distance from the press, not the path length */
	struct device_float_coords *moved = &device->click_lock.moved;

	moved->x += delta->x;
	moved->y += delta->y;

	if (moved->x * moved->x + moved->y * moved->y > device->click_lock.threshold_sq)
		click_lock_handle_event(device, CLICK_LOCK_EVENT_MOTION, time);
}

static uint32_t
click_lock_get_modes(struct libinput_device *device)
{
	return LIBINPUT_CONFIG_CLICK_LOCK_TIMEOUT;
}

static enum libinput_config_status
click_lock_set_mode(struct libinput_device *device,
		    enum libinput_config_click_lock_mode mode)
{
	struct evdev_device *evdev = evdev_device(device);

	evdev->click_lock.mode = mode;

	/* Not deferred until the buttons are up: a locked button is down
	 * by definition and turning the feature off must release it. There
	 * is no event to take the time of that release from. */
	if (mode == LIBINPUT_CONFIG_CLICK_LOCK_DISABLED)
		click_lock_cancel(evdev);

	return LIBINPUT_CONFIG_STATUS_SUCCESS;
}

static enum libinput_config_click_lock_mode
click_lock_get_mode(struct libinput_device *device)
{
	struct evdev_device *evdev = evdev_device(device);

	return evdev->click_lock.mode;
}

static enum libinput_config_click_lock_mode
click_lock_get_default_mode(struct libinput_device *device)
{
	return LIBINPUT_CONFIG_CLICK_LOCK_DISABLED;
}

static enum libinput_config_status
click_lock_set_timeout(struct libinput_device *device, usec_t timeout)
{
	struct evdev_device *evdev = evdev_device(device);

	if (usec_cmp(timeout, MAX_CLICK_LOCK_TIMEOUT) > 0)
		return LIBINPUT_CONFIG_STATUS_INVALID;

	/* A hold in progress keeps its deadline */
	evdev->click_lock.timeout = timeout;

	return LIBINPUT_CONFIG_STATUS_SUCCESS;
}

static usec_t
click_lock_get_timeout(struct libinput_device *device)
{
	struct evdev_device *evdev = evdev_device(device);

	return evdev->click_lock.timeout;
}

static usec_t
click_lock_get_default_timeout(struct libinput_device *device)
{
	return DEFAULT_CLICK_LOCK_TIMEOUT;
}

static const uint32_t click_lock_default_buttons[] = { BTN_LEFT };

static size_t
click_lock_copy_buttons(const uint32_t *from,
			size_t nfrom,
			uint32_t *buttons,
			size_t nbuttons)
{
	size_t count = min(nfrom, nbuttons);

	memcpy(buttons, from, count * sizeof(*buttons));

	return count;
}

static enum libinput_config_status
click_lock_set_buttons(struct libinput_device *device,
		       const uint32_t *buttons,
		       size_t nbuttons)
{
	struct evdev_device *evdev = evdev_device(device);
	uint32_t list[CLICK_LOCK_MAX_BUTTONS];
	size_t count = 0;

	/* A button the device does not have is fine, it stays in the list
	 * and never sends an event */
	for (size_t i = 0; i < nbuttons; i++) {
		uint32_t code = buttons[i];

		if (code > KEY_MAX ||
		    !evdev_usage_is_button(evdev_usage_from_code(EV_KEY, code)))
			return LIBINPUT_CONFIG_STATUS_INVALID;

		if (click_lock_buttons_contain(list, count, code))
			continue;

		if (count == ARRAY_LENGTH(list))
			return LIBINPUT_CONFIG_STATUS_INVALID;

		list[count++] = code;
	}

	memcpy(evdev->click_lock.buttons, list, count * sizeof(*list));
	evdev->click_lock.nbuttons = count;

	/* Like disabling for the button that was taken out, the release
	 * has no event to take its time from either */
	if (!click_lock_buttons_contain(list,
					count,
					evdev_usage_code(evdev->click_lock.button)))
		click_lock_cancel(evdev);

	return LIBINPUT_CONFIG_STATUS_SUCCESS;
}

static size_t
click_lock_get_buttons(struct libinput_device *device,
		       uint32_t *buttons,
		       size_t nbuttons)
{
	struct evdev_device *evdev = evdev_device(device);

	return click_lock_copy_buttons(evdev->click_lock.buttons,
				       evdev->click_lock.nbuttons,
				       buttons,
				       nbuttons);
}

static size_t
click_lock_get_default_buttons(struct libinput_device *device,
			       uint32_t *buttons,
			       size_t nbuttons)
{
	return click_lock_copy_buttons(click_lock_default_buttons,
				       ARRAY_LENGTH(click_lock_default_buttons),
				       buttons,
				       nbuttons);
}

static void
click_lock_store_threshold(struct evdev_device *device, double mm)
{
	double units = mm * device->dpi / 25.4;

	device->click_lock.threshold = mm;
	device->click_lock.threshold_sq = units * units;
}

static enum libinput_config_status
click_lock_set_threshold(struct libinput_device *device, double mm)
{
	struct evdev_device *evdev = evdev_device(device);

	if (!isfinite(mm) || mm < 0.0 || mm > MAX_CLICK_LOCK_THRESHOLD)
		return LIBINPUT_CONFIG_STATUS_INVALID;

	click_lock_store_threshold(evdev, mm);

	return LIBINPUT_CONFIG_STATUS_SUCCESS;
}

static double
click_lock_get_threshold(struct libinput_device *device)
{
	struct evdev_device *evdev = evdev_device(device);

	return evdev->click_lock.threshold;
}

static double
click_lock_get_default_threshold(struct libinput_device *device)
{
	return DEFAULT_CLICK_LOCK_THRESHOLD;
}

void
evdev_init_click_lock(struct evdev_device *device)
{
	device->click_lock.mode = LIBINPUT_CONFIG_CLICK_LOCK_DISABLED;
	device->click_lock.timeout = DEFAULT_CLICK_LOCK_TIMEOUT;
	device->click_lock.nbuttons =
		click_lock_copy_buttons(click_lock_default_buttons,
					ARRAY_LENGTH(click_lock_default_buttons),
					device->click_lock.buttons,
					ARRAY_LENGTH(device->click_lock.buttons));
	click_lock_store_threshold(device, DEFAULT_CLICK_LOCK_THRESHOLD);
	device->click_lock.state = CLICK_LOCK_STATE_IDLE;

	device->click_lock.config.get_modes = click_lock_get_modes;
	device->click_lock.config.set_mode = click_lock_set_mode;
	device->click_lock.config.get_mode = click_lock_get_mode;
	device->click_lock.config.get_default_mode = click_lock_get_default_mode;
	device->click_lock.config.set_timeout = click_lock_set_timeout;
	device->click_lock.config.get_timeout = click_lock_get_timeout;
	device->click_lock.config.get_default_timeout = click_lock_get_default_timeout;
	device->click_lock.config.set_buttons = click_lock_set_buttons;
	device->click_lock.config.get_buttons = click_lock_get_buttons;
	device->click_lock.config.get_default_buttons = click_lock_get_default_buttons;
	device->click_lock.config.set_threshold = click_lock_set_threshold;
	device->click_lock.config.get_threshold = click_lock_get_threshold;
	device->click_lock.config.get_default_threshold =
		click_lock_get_default_threshold;
	device->base.config.click_lock = &device->click_lock.config;
}
