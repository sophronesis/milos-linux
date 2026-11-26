// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <linux/err.h>
#include <linux/init.h>
#include <linux/clk-provider.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/remoteproc/qcom_rproc.h>
#include <linux/slab.h>
#include <dt-bindings/sound/qcom,q6dsp-lpass-ports.h>
#include "q6dsp-lpass-clocks.h"

#define Q6DSP_MAX_CLK_ID			105
#define Q6DSP_LPASS_CLK_ROOT_DEFAULT		0


struct q6dsp_clk {
	struct device *dev;
	int q6dsp_clk_id;
	int attributes;
	int rate;
	uint32_t handle;
	struct clk_hw hw;
};

#define to_q6dsp_clk(_hw) container_of(_hw, struct q6dsp_clk, hw)

struct q6dsp_cc {
	struct device *dev;
	struct q6dsp_clk *clks[Q6DSP_MAX_CLK_ID];
	const struct q6dsp_clk_desc *desc;
	struct notifier_block ssr_nb;
	void *ssr;
};

static int clk_q6dsp_prepare(struct clk_hw *hw)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);
	struct q6dsp_cc *cc = dev_get_drvdata(clk->dev);

	return cc->desc->lpass_set_clk(clk->dev, clk->q6dsp_clk_id, clk->attributes,
				     Q6DSP_LPASS_CLK_ROOT_DEFAULT, clk->rate);
}

static void clk_q6dsp_unprepare(struct clk_hw *hw)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);
	struct q6dsp_cc *cc = dev_get_drvdata(clk->dev);

	cc->desc->lpass_set_clk(clk->dev, clk->q6dsp_clk_id, clk->attributes,
			      Q6DSP_LPASS_CLK_ROOT_DEFAULT, 0);
}

static int clk_q6dsp_set_rate(struct clk_hw *hw, unsigned long rate,
			      unsigned long parent_rate)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);

	clk->rate = rate;

	return 0;
}

static unsigned long clk_q6dsp_recalc_rate(struct clk_hw *hw,
					   unsigned long parent_rate)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);

	return clk->rate;
}

static int clk_q6dsp_determine_rate(struct clk_hw *hw,
				    struct clk_rate_request *req)
{
	return 0;
}

static const struct clk_ops clk_q6dsp_ops = {
	.prepare	= clk_q6dsp_prepare,
	.unprepare	= clk_q6dsp_unprepare,
	.set_rate	= clk_q6dsp_set_rate,
	.determine_rate = clk_q6dsp_determine_rate,
	.recalc_rate	= clk_q6dsp_recalc_rate,
};

static int clk_vote_q6dsp_block(struct clk_hw *hw)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);
	struct q6dsp_cc *cc = dev_get_drvdata(clk->dev);

	return cc->desc->lpass_vote_clk(clk->dev, clk->q6dsp_clk_id,
				  clk_hw_get_name(&clk->hw), &clk->handle);
}

static void clk_unvote_q6dsp_block(struct clk_hw *hw)
{
	struct q6dsp_clk *clk = to_q6dsp_clk(hw);
	struct q6dsp_cc *cc = dev_get_drvdata(clk->dev);

	cc->desc->lpass_unvote_clk(clk->dev, clk->q6dsp_clk_id, clk->handle);
}

static const struct clk_ops clk_vote_q6dsp_ops = {
	.prepare	= clk_vote_q6dsp_block,
	.unprepare	= clk_unvote_q6dsp_block,
};


static struct clk_hw *q6dsp_of_clk_hw_get(struct of_phandle_args *clkspec,
					  void *data)
{
	struct q6dsp_cc *cc = data;
	unsigned int idx = clkspec->args[0];
	unsigned int attr = clkspec->args[1];

	if (idx >= Q6DSP_MAX_CLK_ID || attr > LPASS_CLK_ATTRIBUTE_COUPLE_DIVISOR) {
		dev_err(cc->dev, "Invalid clk specifier (%d, %d)\n", idx, attr);
		return ERR_PTR(-EINVAL);
	}

	if (cc->clks[idx]) {
		cc->clks[idx]->attributes = attr;
		return &cc->clks[idx]->hw;
	}

	return ERR_PTR(-ENOENT);
}

static bool q6dsp_clock_is_consumer(struct device_node *np,
				    struct device_node *provider)
{
	struct of_phandle_args args;
	int i = 0;

	while (!of_parse_phandle_with_args(np, "clocks", "#clock-cells", i++,
					   &args)) {
		of_node_put(args.np);
		if (args.np == provider)
			return true;
	}

	return false;
}

/*
 * These clocks are votes on the DSP and are gone once it stops. fw_devlink
 * ordered their consumers against the remoteproc device instead of this one,
 * which did not exist yet when the remoteproc probed, so nothing unbinds them
 * and they go on using registers that are no longer clocked.
 */
static void q6dsp_clock_release_consumers(struct device *dev, bool reprobe)
{
	struct device_node *np;

	for_each_node_with_property(np, "clocks") {
		struct platform_device *consumer;

		if (!q6dsp_clock_is_consumer(np, dev->of_node))
			continue;

		consumer = of_find_device_by_node(np);
		if (!consumer)
			continue;

		device_release_driver(&consumer->dev);
		/* With the provider gone it defers until the clocks are back. */
		if (reprobe && device_attach(&consumer->dev) < 0)
			dev_dbg(dev, "%s deferred\n", dev_name(&consumer->dev));
		put_device(&consumer->dev);
	}
}

/* The consumers need a DSP that still answers to shut their hardware down. */
static int q6dsp_clock_ssr_notify(struct notifier_block *nb,
				  unsigned long event, void *data)
{
	struct q6dsp_cc *cc = container_of(nb, struct q6dsp_cc, ssr_nb);

	if (event == QCOM_SSR_BEFORE_SHUTDOWN)
		q6dsp_clock_release_consumers(cc->dev, false);

	return NOTIFY_OK;
}

/* Runs after the provider is deleted and before the clocks are. */
static void q6dsp_clock_release(void *data)
{
	struct q6dsp_cc *cc = data;

	if (!IS_ERR_OR_NULL(cc->ssr))
		qcom_unregister_ssr_notifier(cc->ssr, &cc->ssr_nb);

	q6dsp_clock_release_consumers(cc->dev, true);
}

int q6dsp_clock_dev_probe(struct platform_device *pdev)
{
	struct q6dsp_cc *cc;
	struct device *dev = &pdev->dev;
	const struct q6dsp_clk_init *q6dsp_clks;
	const struct q6dsp_clk_desc *desc;
	int i, ret;

	cc = devm_kzalloc(dev, sizeof(*cc), GFP_KERNEL);
	if (!cc)
		return -ENOMEM;

	desc = of_device_get_match_data(&pdev->dev);
	if (!desc)
		return -EINVAL;

	cc->desc = desc;
	cc->dev = dev;
	q6dsp_clks = desc->clks;

	/*
	 * The clock ops fetch the controller through drvdata. Registering a
	 * clock can already invoke them: when this device is re-probed after
	 * a DSP restart, the consumers left behind hold the old clocks
	 * prepared, and __clk_register() migrates that prepare state onto
	 * the new parent from inside the registration.
	 */
	dev_set_drvdata(dev, cc);

	for (i = 0; i < desc->num_clks; i++) {
		unsigned int id = q6dsp_clks[i].clk_id;
		struct clk_init_data init = {
			.name =  q6dsp_clks[i].name,
		};
		struct q6dsp_clk *clk;

		clk = devm_kzalloc(dev, sizeof(*clk), GFP_KERNEL);
		if (!clk)
			return -ENOMEM;

		clk->dev = dev;
		clk->q6dsp_clk_id = q6dsp_clks[i].q6dsp_clk_id;
		clk->rate = q6dsp_clks[i].rate;
		clk->hw.init = &init;

		if (clk->rate)
			init.ops = &clk_q6dsp_ops;
		else
			init.ops = &clk_vote_q6dsp_ops;

		cc->clks[id] = clk;

		ret = devm_clk_hw_register(dev, &clk->hw);
		if (ret)
			return ret;
	}

	cc->ssr_nb.notifier_call = q6dsp_clock_ssr_notify;
	cc->ssr = qcom_register_ssr_notifier("lpass", &cc->ssr_nb);

	ret = devm_add_action_or_reset(dev, q6dsp_clock_release, cc);
	if (ret)
		return ret;

	return devm_of_clk_add_hw_provider(dev, q6dsp_of_clk_hw_get, cc);
}
EXPORT_SYMBOL_GPL(q6dsp_clock_dev_probe);
