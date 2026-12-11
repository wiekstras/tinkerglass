/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RK_AIRCRAFT_ORDER_H
#define RK_AIRCRAFT_ORDER_H

struct rk_aircraft_order {
    int count, o4, pro;
};

static inline int rk_aircraft_priority(const struct rk_aircraft_order *order)
{
    return order->o4 >= 0 && order->pro >= 0 && order->o4 < order->count &&
           order->pro < order->count && order->o4 != order->pro;
}

static inline int rk_aircraft_analog_row(const struct rk_aircraft_order *order)
{
    return order->count <= 0 ? -1 : rk_aircraft_priority(order) ? 0 : order->count;
}

/* Return the stock index. ANALOG has no native index. */
static inline int rk_aircraft_stock_row(const struct rk_aircraft_order *order, int row)
{
    if (row < 0 || row >= order->count + 1 || row == rk_aircraft_analog_row(order)) return -1;
    if (!rk_aircraft_priority(order)) return row;
    if (row == 1) return order->o4;
    if (row == 2) return order->pro;
    int index = row - 3;
    int first = order->o4 < order->pro ? order->o4 : order->pro;
    int second = order->o4 < order->pro ? order->pro : order->o4;
    if (index >= first) index++;
    if (index >= second) index++;
    return index;
}

static inline int rk_aircraft_view_row(const struct rk_aircraft_order *order, int index)
{
    if (!rk_aircraft_priority(order) || index < 0 || index >= order->count) return index;
    if (index == order->o4) return 1;
    if (index == order->pro) return 2;
    return index + 3 - (index > order->o4) - (index > order->pro);
}

#endif
