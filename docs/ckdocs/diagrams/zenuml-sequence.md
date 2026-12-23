---
description: A ZenUML sequence diagram example rendered by ckdocs, written in ZenUML's code-like syntax.
---
# ZenUML sequence

[All diagram examples](../mermaid.md#diagram-examples)

> [!NOTE]
> ZenUML is a plugin of its own for Mermaid.js. A renderer that has not loaded
> it, such as the preview of a forge, may show an error in place of the
> diagram; the [sequence diagram](sequence-diagram.md) is part of Mermaid itself.

**Source**

````markdown
```mermaid
zenuml
    title Order flow
    User->Web: place order
    Web->API.createOrder()
    API->DB: insert
    API->Web: 201
    Web->User: confirmation
```
````

**Diagram**

```mermaid
zenuml
    title Order flow
    User->Web: place order
    Web->API.createOrder()
    API->DB: insert
    API->Web: 201
    Web->User: confirmation
```
