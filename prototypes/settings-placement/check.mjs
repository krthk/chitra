// Development-only browser checks. No application dependencies are added.
import assert from "node:assert/strict";
import { mkdir, writeFile } from "node:fs/promises";
const { chromium } = await import(
  process.env.PLAYWRIGHT_MODULE || "playwright"
);
const browser = await chromium.launch({
  headless: true,
  ...(process.env.CHROME_PATH
    ? { executablePath: process.env.CHROME_PATH }
    : {}),
});
const page = await browser.newPage({ viewport: { width: 1480, height: 1080 } });
const errors = [];
page.on("pageerror", (e) => errors.push(e.message));
page.on("response", (r) => {
  if (r.status() >= 400)
    errors.push(`${r.status()} ${new URL(r.url()).pathname}`);
});
const results = [];
const output = process.env.PROTOTYPE_EVIDENCE || "build/settings-prototype";
await mkdir(output, { recursive: true });
async function settledClose() {
  await page.waitForFunction(
    () =>
      !document.querySelector("#dialog").open &&
      !document.activeElement.closest("dialog"),
  );
}
async function check(name, fn) {
  await fn();
  results.push(`PASS ${name}`);
}
try {
  await page.goto(process.env.PROTOTYPE_URL || "http://localhost:4317");
  await check("all local CC0 thumbnails decode", async () => {
    await page.locator(".photo img").evaluateAll(async (imgs) => {
      await Promise.all(
        imgs.map((img) => {
          img.loading = "eager";
          return img.decode();
        }),
      );
    });
    assert.equal(await page.locator(".photo img").count(), 36);
    assert.equal(
      await page
        .locator(".photo img")
        .evaluateAll((imgs) => imgs.filter((i) => i.naturalWidth > 0).length),
      36,
    );
  });
  await check(
    "option 1 opens Preferences and preserves preview settings",
    async () => {
      await page.locator("#header-gear").click();
      assert.equal(
        await page.locator("#dialog-title").textContent(),
        "Preferences",
      );
      await page.locator("#pref-cache").selectOption("20 GB");
      await page.locator("#save-preferences").click();
      await page.locator("#header-gear").click();
      assert.equal(await page.locator("#pref-cache").inputValue(), "20 GB");
      await page.keyboard.press("Escape");
      await settledClose();
      assert.equal(
        await page
          .locator("#header-gear")
          .evaluate((e) => e === document.activeElement),
        true,
      );
    },
  );
  await page.screenshot({
    path: `${output}/01-sidebar-dark.png`,
    fullPage: true,
    animations: "disabled",
  });
  await check(
    "option 2 exposes all four actions and closes on outside click",
    async () => {
      await page.locator('.option[data-option="2"]').click();
      assert.equal(await page.locator("#app-menu").isVisible(), true);
      assert.equal(await page.locator("#app-menu button").count(), 4);
      assert.equal(await page.locator("#header-gear").isVisible(), false);
      await page.screenshot({
        path: `${output}/02-menu-dark.png`,
        fullPage: true,
        animations: "disabled",
      });
      await page.locator("#view-title").click();
      assert.equal(await page.locator("#app-menu").isVisible(), false);
    },
  );
  await check(
    "all four app menu entries open and reopen their matching dialogs",
    async () => {
      for (const [action, title] of [
        ["preferences", "Preferences"],
        ["shortcuts", "Keyboard shortcuts"],
        ["diagnostics", "Diagnostics"],
        ["about", "About Chitra"],
      ]) {
        await page.locator("#brand-menu").click();
        await page.locator(`[data-dialog="${action}"]`).click();
        assert.equal(await page.locator("#dialog-title").textContent(), title);
        await page.locator("#close-dialog").click();
        await settledClose();
        assert.equal(
          await page
            .locator("#brand-menu")
            .evaluate((e) => e === document.activeElement),
          true,
        );
      }
    },
  );
  await check("keyboard menu navigation and Escape return focus", async () => {
    await page.locator("#brand-menu").focus();
    await page.keyboard.press("ArrowDown");
    assert.equal(
      await page
        .locator('[data-dialog="preferences"]')
        .evaluate((e) => e === document.activeElement),
      true,
    );
    await page.keyboard.press("ArrowDown");
    await page.keyboard.press("Enter");
    assert.equal(
      await page.locator("#dialog-title").textContent(),
      "Keyboard shortcuts",
    );
    await page.keyboard.press("Escape");
    await settledClose();
    await page.keyboard.press("ArrowDown");
    await page.keyboard.press("End");
    assert.equal(
      await page
        .locator('[data-dialog="about"]')
        .evaluate((e) => e === document.activeElement),
      true,
    );
    await page.keyboard.press("Escape");
    await settledClose();
    assert.equal(await page.locator("#app-menu").isVisible(), false);
  });
  await check(
    "option 3 stays clickable with the sidebar hidden; Ctrl+, works in all options",
    async () => {
      for (let n = 1; n <= 3; n++) {
        await page.locator(`.option[data-option="${n}"]`).click();
        await page.locator("#toggle-sidebar").click();
        await page.keyboard.press("Control+,");
        assert.equal(
          await page.locator("#dialog-title").textContent(),
          "Preferences",
        );
        await page.keyboard.press("Escape");
        await settledClose();
        if (n === 3) {
          assert.equal(await page.locator("#toolbar-gear").isVisible(), true);
          await page.locator("#toolbar-gear").click();
          assert.equal(
            await page.locator("#dialog-title").textContent(),
            "Preferences",
          );
          await page.keyboard.press("Escape");
          await settledClose();
        }
      }
    },
  );
  await page.locator("#toggle-sidebar").click();
  await page.locator("#theme-toggle").click();
  await page.screenshot({
    path: `${output}/03-toolbar-light.png`,
    fullPage: true,
    animations: "disabled",
  });
  await check(
    "syncing header controls do not overlap for any option",
    async () => {
      for (let n = 1; n <= 3; n++) {
        await page.locator(`.option[data-option="${n}"]`).click();
        await page.locator("#sync-state").selectOption("syncing");
        const rects = await page.locator(".sidebar-header").evaluate((el) => {
          const brand = el.querySelector(".brand-slot").getBoundingClientRect();
          const actions = el
            .querySelector(".header-actions")
            .getBoundingClientRect();
          return { brandRight: brand.right, actionsLeft: actions.left };
        });
        assert.ok(rects.brandRight <= rects.actionsLeft + 1);
      }
    },
  );
  await check("offline recovery preserves the photo library", async () => {
    await page.locator("#sync-state").selectOption("offline");
    assert.equal(await page.locator("#sync-banner").isVisible(), true);
    assert.equal(await page.locator(".photo").count(), 36);
    await page.locator("#retry").click();
    assert.equal(await page.locator("#sync-banner").isVisible(), false);
  });
  await check(
    "compact preview and light theme retain menu access",
    async () => {
      await page.locator("#window-size").selectOption("compact");
      await page.locator('.option[data-option="2"]').click();
      assert.equal(await page.locator("#app-menu").isVisible(), true);
      assert.equal(
        await page.locator("#app").getAttribute("data-theme"),
        "light",
      );
      await page.locator('[data-dialog="preferences"]').click();
      await page.keyboard.press("Escape");
      await settledClose();
    },
  );
  await check(
    "Favorites uses known photo identity and viewer renders that photo",
    async () => {
      await page.locator('[data-view="Favorites"]').click();
      assert.equal(await page.locator(".photo").count(), 9);
      await page.locator(".photo").first().click();
      assert.equal(
        await page.locator(".viewer-image").getAttribute("src"),
        "assets/photo-01.jpg",
      );
      await page.keyboard.press("Escape");
      await settledClose();
    },
  );
  await check("fullscreen preview enters and exits", async () => {
    await page.locator("#expand-preview").click();
    await page.waitForFunction(() => document.fullscreenElement?.id === "app");
    await page.evaluate(() => document.exitFullscreen());
    await page.waitForFunction(() => !document.fullscreenElement);
  });
  await check(
    "320px layout has no document or menu horizontal overflow",
    async () => {
      await page.setViewportSize({ width: 320, height: 900 });
      await page.locator('.option[data-option="2"]').click();
      assert.equal(
        await page.evaluate(
          () => document.documentElement.scrollWidth <= innerWidth,
        ),
        true,
      );
      const [menu, app] = await Promise.all([
        page.locator("#app-menu").boundingBox(),
        page.locator("#app").boundingBox(),
      ]);
      assert.ok(menu.x >= app.x && menu.x + menu.width <= app.x + app.width);
    },
  );
  await check("no JavaScript or HTTP errors", async () =>
    assert.deepEqual(errors, []),
  );
  for (const [n, theme, name] of [
    [1, "dark", "01-sidebar-dark"],
    [2, "dark", "02-menu-dark"],
    [3, "light", "03-toolbar-light"],
  ]) {
    const shot = await browser.newPage({
      viewport: { width: 1480, height: 1080 },
    });
    await shot.goto(
      `${process.env.PROTOTYPE_URL || "http://localhost:4317"}/?option=${n}`,
    );
    await shot.locator(".photo img").evaluateAll(async (imgs) => {
      await Promise.all(
        imgs.map((i) => {
          i.loading = "eager";
          return i.decode();
        }),
      );
    });
    if (theme === "light") await shot.locator("#theme-toggle").click();
    await shot.screenshot({
      path: `${output}/${name}.png`,
      fullPage: true,
      animations: "disabled",
    });
    await shot.close();
  }
  console.log(results.join("\n"));
  await writeFile(
    `${output}/scorecard.md`,
    `# Settings placement prototype\n\n${results.map((r) => `- ${r}`).join("\n")}\n\nNative Qt tests, live iCloud, and performance checks: NOT_RUN (standalone design prototype; app code unchanged).\n`,
  );
} finally {
  await browser.close();
}
