// Rewrites the generated table in supported-planes.md from ../profiles/*.yaml.
import { readdirSync, readFileSync, writeFileSync } from "node:fs";
import { parse } from "yaml";

const BEGIN = "<!-- BEGIN GENERATED SUPPORTED PLANES -->";
const END = "<!-- END GENERATED SUPPORTED PLANES -->";
const profilesDir = new URL("../profiles/", import.meta.url);
const page = new URL("supported-planes.md", import.meta.url);

const code = (text) => "`" + text.replaceAll("`", "\\`") + "`";

const files = readdirSync(profilesDir)
  .filter((name) => /\.yaml$/i.test(name) && name.toLowerCase() !== "default.yaml")
  .sort();

const rows = files.map((file) => {
  // failsafe: every value stays the text in the file (a selector may look like a number)
  const { metadata } = parse(readFileSync(new URL(encodeURIComponent(file), profilesDir), "utf8"), {
    schema: "failsafe",
  });
  const name = (metadata?.name ?? "").trim().replaceAll("|", "\\|") || "-";
  const selectors = (metadata?.selectors || []).map((s) => s.trim()).filter(Boolean);
  return `| ${code(file)} | ${name} | ${selectors.map(code).join("<br>") || "-"} |`;
});

const table = `There are currently \`${files.length}\` profile files. The \`Matches\` column shows the exact
\`metadata.selectors\` values used by runtime profile selection, so a single
profile can cover multiple aircraft variants.

| Profile file | Display name | Matches (\`metadata.selectors\`) |
| --- | --- | --- |
${rows.join("\n")}`;

const content = readFileSync(page, "utf8");
const begin = content.indexOf(BEGIN);
const end = content.indexOf(END);
if (begin < 0 || end <= begin) throw new Error(`markers not found in ${page.pathname}`);
writeFileSync(page, content.slice(0, begin + BEGIN.length) + "\n" + table + "\n" + content.slice(end));
