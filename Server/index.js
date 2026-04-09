const express = require('express');
const fs = require('fs');
const app = express();
app.use(express.json());
app.use(express.static('public')); // отдаём фронтенд из папки public

// загружаем JSON индекс
const rawIndex = fs.readFileSync('index.json');
const index = JSON.parse(rawIndex);

app.post('/search', (req, res) => {
    const query = req.body.query.toLowerCase();
    const results = [];

    for (const [url, data] of Object.entries(index)) {
        const text = (data.title + " " + data.content).toLowerCase();
        if (text.includes(query)) {
            results.push({ url, title: data.title });
        }
    }

    res.json({ results });
});

app.listen(3000, () => console.log('Server running at http://localhost:3000'));