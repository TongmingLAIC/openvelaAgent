/*
 * Copyright (C) 2026 Xiaomi Corporation
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

module.exports = {
  extends: [
    "stylelint-config-standard",
    "stylelint-config-recess-order"
    // "stylelint-selector-bem-pattern"
  ],
  ignoreFiles: ["node_modules", "test", "dist", "**/*.js"],
  rules: {
    "no-descending-specificity": null,
    "color-hex-case": "lower",
    "color-hex-length": "short",
    "at-rule-no-unknown": null,
    "block-no-empty": null,
    "selector-pseudo-class-no-unknown": [
      true,
      {
        ignorePseudoClasses: ["blur"]
      }
    ],
    "property-no-unknown": [
      true,
      {
        ignoreProperties: [
          "placeholder-color",
          "gradient-start",
          "gradient-center",
          "gradient-end",
          "caret-color",
          "selected-color",
          "block-color"
        ]
      }
    ],
    "max-line-length": null,
    // "indentation": 2,
    // "no-empty-source": null,
    "selector-type-no-unknown": [
      true,
      {
        ignoreTypes: ["selected-color", "block-color"]
      }
    ]
  }
}
