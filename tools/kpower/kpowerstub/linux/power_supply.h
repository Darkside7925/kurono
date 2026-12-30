#pragma once
#include <linux/kernel.h>

enum power_supply_property {
	POWER_SUPPLY_PROP_STATUS = 0,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_ENERGY_NOW,
	POWER_SUPPLY_PROP_ENERGY_FULL,
	POWER_SUPPLY_PROP_POWER_NOW,
};
enum {
	POWER_SUPPLY_STATUS_UNKNOWN = 0,
	POWER_SUPPLY_STATUS_CHARGING,
	POWER_SUPPLY_STATUS_DISCHARGING,
	POWER_SUPPLY_STATUS_NOT_CHARGING,
	POWER_SUPPLY_STATUS_FULL,
};
union power_supply_propval { int intval; };
struct power_supply { int dummy; };
struct power_supply *power_supply_get_by_name(const char *name);
int power_supply_get_property(struct power_supply *psy, enum power_supply_property p,
			      union power_supply_propval *v);
void power_supply_put(struct power_supply *psy);
