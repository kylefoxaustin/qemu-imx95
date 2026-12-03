/*
 * QTest for the i.MX 95 MSI DeviceID plumbing: the NETC IERB, the HSIO PCIe
 * requester-ID LUT, and the second EMDIO clause-22 PHY.
 *
 * Copyright (c) 2026, Schreibikus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The end-to-end MSI path (ITS tables, doorbell write, DeviceID rewrite) is
 * covered by the guest tests; setting up ITS tables by hand is too large for
 * a qtest.
 */

#include "qemu/osdep.h"
#include "libqtest.h"

#define IERB_BASE         0x4cde0000ULL
#define IERB_E0FAUXR      0x3044
#define IERB_E1FAUXR      0x3144
#define IERB_E2FAUXR      0x3244
#define IERB_T0FAUXR      0x444
#define IERB_V3FAUXR      0x40c4
#define IERB_SOME_OTHER   0x1010        /* LBCR(0): plain storage */

#define PCIE0_APP         0x4c340000ULL
#define LUT_ACSCTRL       0x1008
#define LUT_DATA1         0x100c
#define LUT_DATA2         0x1010
#define LUT_RWA           (1u << 16)
#define LUT_VLD           (1u << 31)

#define EMDIO_ECAM        0x4cb00000ULL
#define EMDIO_BAR0        0x4cce0000ULL
#define EMDIO_MDIO        (EMDIO_BAR0 + 0x1c00)
#define MDIO_CFG          0x0
#define MDIO_CTL          0x4
#define MDIO_DATA         0x8
#define MDIO_CTL_READ     (1u << 15)
#define MDIO_CFG_RD_ER    (1u << 1)

static void test_ierb(void)
{
    QTestState *qts = qtest_init("-machine imx95-19x19-evk");

    /* Documented reset values of the function auxiliary registers. */
    g_assert_cmphex(qtest_readl(qts, IERB_BASE + IERB_E0FAUXR), ==, 2);
    g_assert_cmphex(qtest_readl(qts, IERB_BASE + IERB_E1FAUXR), ==, 3);
    g_assert_cmphex(qtest_readl(qts, IERB_BASE + IERB_E2FAUXR), ==, 2);
    g_assert_cmphex(qtest_readl(qts, IERB_BASE + IERB_T0FAUXR), ==, 1);
    g_assert_cmphex(qtest_readl(qts, IERB_BASE + IERB_V3FAUXR), ==, 7);

    /* What Linux's imx95_ierb_init() writes is kept. */
    qtest_writel(qts, IERB_BASE + IERB_E0FAUXR, 0);
    qtest_writel(qts, IERB_BASE + IERB_E1FAUXR, 3);
    qtest_writel(qts, IERB_BASE + IERB_E2FAUXR, 4);
    qtest_writel(qts, IERB_BASE + IERB_T0FAUXR, 7);
    qtest_writel(qts, IERB_BASE + IERB_SOME_OTHER, 0x1234);
    g_assert_cmphex(qtest_readl(qts, IERB_BASE + IERB_E0FAUXR), ==, 0);
    g_assert_cmphex(qtest_readl(qts, IERB_BASE + IERB_E1FAUXR), ==, 3);
    g_assert_cmphex(qtest_readl(qts, IERB_BASE + IERB_E2FAUXR), ==, 4);
    g_assert_cmphex(qtest_readl(qts, IERB_BASE + IERB_T0FAUXR), ==, 7);
    g_assert_cmphex(qtest_readl(qts, IERB_BASE + IERB_SOME_OTHER), ==, 0x1234);

    qtest_quit(qts);
}

static uint32_t lut_read(QTestState *qts, int entry, uint32_t *data2)
{
    qtest_writel(qts, PCIE0_APP + LUT_ACSCTRL, LUT_RWA | entry);
    *data2 = qtest_readl(qts, PCIE0_APP + LUT_DATA2);
    return qtest_readl(qts, PCIE0_APP + LUT_DATA1);
}

static void test_lut(void)
{
    QTestState *qts = qtest_init("-machine imx95-19x19-evk");
    uint32_t d1, d2;

    /* All entries start invalid. */
    d1 = lut_read(qts, 0, &d2);
    g_assert_cmphex(d1 & LUT_VLD, ==, 0);

    /* Stage and commit entry 3, as imx_pcie_add_lut() does (RWA clear). */
    qtest_writel(qts, PCIE0_APP + LUT_DATA1, LUT_VLD | 0x17);
    qtest_writel(qts, PCIE0_APP + LUT_DATA2, (0x0100u << 16) | 0xffff);
    qtest_writel(qts, PCIE0_APP + LUT_ACSCTRL, 3);

    /* Entry 5 is untouched: a RWA read of it overwrites the staging pair. */
    d1 = lut_read(qts, 5, &d2);
    g_assert_cmphex(d1, ==, 0);
    g_assert_cmphex(d2, ==, 0);

    /* Reading entry 3 back with RWA returns what was committed. */
    d1 = lut_read(qts, 3, &d2);
    g_assert_cmphex(d1, ==, LUT_VLD | 0x17);
    g_assert_cmphex(d2, ==, (0x0100u << 16) | 0xffff);

    /* Staging alone commits nothing. */
    qtest_writel(qts, PCIE0_APP + LUT_DATA1, LUT_VLD | 0x01);
    qtest_writel(qts, PCIE0_APP + LUT_DATA2, 0x55550000u | 0xffff);
    d1 = lut_read(qts, 4, &d2);
    g_assert_cmphex(d1, ==, 0);

    /* Remove entry 3 the way imx_pcie_remove_lut() does. */
    lut_read(qts, 3, &d2);
    qtest_writel(qts, PCIE0_APP + LUT_DATA1, 0);
    qtest_writel(qts, PCIE0_APP + LUT_DATA2, 0);
    qtest_writel(qts, PCIE0_APP + LUT_ACSCTRL, 3);
    d1 = lut_read(qts, 3, &d2);
    g_assert_cmphex(d1, ==, 0);
    g_assert_cmphex(d2, ==, 0);

    qtest_quit(qts);
}

static uint32_t mdio_c22_read(QTestState *qts, int phy, int reg)
{
    qtest_writel(qts, EMDIO_MDIO + MDIO_CFG, 0);        /* clause 22 */
    qtest_writel(qts, EMDIO_MDIO + MDIO_CTL,
                 MDIO_CTL_READ | (phy << 5) | reg);
    return qtest_readl(qts, EMDIO_MDIO + MDIO_DATA);
}

static void test_emdio_c22(void)
{
    QTestState *qts = qtest_init("-machine imx95-19x19-evk");

    /* Map EMDIO's BAR0 (devfn 00.0 on the second NETC ECAM). */
    qtest_writel(qts, EMDIO_ECAM + 0x10, EMDIO_BAR0);
    qtest_writew(qts, EMDIO_ECAM + 0x04, 0x6);

    /* PHYs at 1 (EVK, FRDM) and 2 (FRDM) both report the generic ID. */
    g_assert_cmphex(mdio_c22_read(qts, 1, 2), ==, 0x0000);
    g_assert_cmphex(mdio_c22_read(qts, 1, 3), ==, 0x00a0);
    g_assert_cmphex(mdio_c22_read(qts, 2, 2), ==, 0x0000);
    g_assert_cmphex(mdio_c22_read(qts, 2, 3), ==, 0x00a0);

    /* Address 3 has no clause-22 device. */
    mdio_c22_read(qts, 3, 3);
    g_assert_cmphex(qtest_readl(qts, EMDIO_MDIO + MDIO_CFG) & MDIO_CFG_RD_ER,
                    ==, MDIO_CFG_RD_ER);

    qtest_quit(qts);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);

    qtest_add_func("/imx95/msi/ierb", test_ierb);
    qtest_add_func("/imx95/msi/lut", test_lut);
    qtest_add_func("/imx95/msi/emdio-c22", test_emdio_c22);

    return g_test_run();
}
